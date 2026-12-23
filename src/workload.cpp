// Allocator Lab 1.0.0
// Workload generation implementation.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "allocator_lab/workload.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <set>
#include <utility>

#include "allocator_lab/config.hpp"
#include "allocator_lab/detail/rng.hpp"

namespace allocator_lab {
namespace {

Error invalid(const char* what) { return make_error(ErrorCode::invalid_config, what); }

double log2_size(std::size_t v) { return std::log2(static_cast<double>(v)); }
std::size_t clamp_size(double v, const WorkloadConfig& c) {
    return static_cast<std::size_t>(std::clamp(v, static_cast<double>(c.min_size), static_cast<double>(c.max_size)));
}

class Generator {
public:
    Generator(const WorkloadConfig& cfg, Trace& out) : cfg_(cfg), out_(out), rng_(cfg.seed) {
        warmup_end_ = static_cast<std::uint64_t>(cfg.warmup_fraction * static_cast<double>(cfg.operations));
        cooldown_start_ = cfg.operations - static_cast<std::uint64_t>(cfg.cooldown_fraction * static_cast<double>(cfg.operations));
    }

    void run() {
        for (step_ = 0; step_ < cfg_.operations; ++step_) {
            switch (choose()) {
                case TraceOperationType::Allocate: allocate(); break;
                case TraceOperationType::Free: release(); break;
                default: reallocate(); break;
            }
        }
        if (cfg_.release_to_zero) while (!live_.empty()) release();
    }

private:
    struct Live {
        AllocationId id = 0;
        std::size_t size = 0, alignment = 0;
        WorkerId worker = 0;
        std::uint32_t tag = 0;
        std::pair<std::uint64_t, std::uint64_t> turn;   // the smallest one is freed next
    };

    bool chance(double p) { return p > 0.0 && rng_.next01() < p; }

    // The live target grows during the warm-up and falls to nothing in the cooldown.
    std::uint64_t target() const {
        const double t = static_cast<double>(cfg_.live_target), done = static_cast<double>(step_) / static_cast<double>(cfg_.operations);
        if (done < cfg_.warmup_fraction) return static_cast<std::uint64_t>(done / cfg_.warmup_fraction * t);
        if (done > 1.0 - cfg_.cooldown_fraction) return static_cast<std::uint64_t>((1.0 - done) / cfg_.cooldown_fraction * t);
        return cfg_.live_target;
    }

    TraceOperationType choose() {
        const std::uint64_t want = target(), have = live_.size();
        if (have == 0) return TraceOperationType::Allocate;
        if (cfg_.working_set_target != 0 && live_bytes_ > cfg_.working_set_target) { burst_ = 0; return TraceOperationType::Free; }
        if (burst_ != 0) { --burst_; return TraceOperationType::Allocate; }
        const double ratio = cfg_.alloc_free_ratio;
        if (have < want) return chance(0.3 * (1.0 - ratio)) ? TraceOperationType::Free : TraceOperationType::Allocate;
        if (have > want) return TraceOperationType::Free;
        if (chance(cfg_.burstiness * 0.05)) { burst_ = rng_.next(want / 4 + 1); return TraceOperationType::Allocate; }
        const double r = rng_.next01();
        if (r < cfg_.realloc_fraction) return TraceOperationType::Reallocate;
        return r < cfg_.realloc_fraction + (1.0 - cfg_.realloc_fraction) * ratio / (1.0 + ratio) ? TraceOperationType::Allocate : TraceOperationType::Free;
    }

    std::size_t choose_size() {
        if (!recent_.empty() && chance(cfg_.temporal_locality)) return recent_[static_cast<std::size_t>(rng_.next(recent_.size()))];
        const std::size_t s = draw_size();
        if (cfg_.temporal_locality > 0.0) {
            if (recent_.size() < 8) recent_.push_back(s); else recent_[recent_at_++ % 8] = s;
        }
        return s;
    }

    std::size_t draw_size() {
        const std::size_t lo = cfg_.min_size, hi = cfg_.max_size;
        const double doublings = log2_size(hi) - log2_size(lo);
        switch (cfg_.size_dist) {
            case SizeDistribution::Fixed: return hi;
            case SizeDistribution::Uniform: return static_cast<std::size_t>(rng_.next_in(lo, hi));
            case SizeDistribution::LogUniform: return clamp_size(std::exp2(log2_size(lo) + rng_.next01() * doublings), cfg_);
            case SizeDistribution::Geometric: {
                double v = static_cast<double>(lo);
                while (v < static_cast<double>(hi) && rng_.next01() < 0.5) v *= 2.0;
                return clamp_size(v, cfg_);
            }
            case SizeDistribution::Bimodal: return rng_.next01() < 0.7 ? lo : hi;
            case SizeDistribution::MultiModal:
                if (!cfg_.multimodal_peaks.empty()) return cfg_.multimodal_peaks[static_cast<std::size_t>(rng_.next(cfg_.multimodal_peaks.size()))];
                return rng_.next01() < 0.5 ? lo : clamp_size(static_cast<double>(lo) * 8.0 + 32.0, cfg_);
            case SizeDistribution::PowerLaw: {
                const double range = static_cast<double>(lo) / static_cast<double>(hi);
                return clamp_size(static_cast<double>(lo) / (1.0 - rng_.next01() * (1.0 - range)), cfg_);
            }
            case SizeDistribution::Histogram: {
                std::uint64_t total = 0;
                for (std::size_t w : cfg_.size_histogram) total += w;
                std::uint64_t r = rng_.next(total);
                std::size_t pick = 0;
                while (r >= cfg_.size_histogram[pick]) r -= cfg_.size_histogram[pick++];
                const std::size_t steps = cfg_.size_histogram.size() - 1;
                return steps == 0 ? lo : clamp_size(std::exp2(log2_size(lo) + doublings * static_cast<double>(pick) / static_cast<double>(steps)), cfg_);
            }
            case SizeDistribution::CallerSequence: return cfg_.size_sequence[sizes_used_++ % cfg_.size_sequence.size()];
        }
        return lo;
    }

    std::size_t choose_alignment(std::size_t size) {
        switch (cfg_.alignment_dist) {
            case AlignmentDistribution::Natural: return 0;
            case AlignmentDistribution::Fixed:
                return cfg_.alignments.empty() ? 0 : cfg_.alignments[static_cast<std::size_t>(rng_.next(cfg_.alignments.size()))];
            case AlignmentDistribution::UniformPow2: {
                static constexpr std::size_t choices[] = { 8, 16, 32, 64, 128, 256, 512, 4096 };
                const std::size_t a = choices[rng_.next(8)];
                return a > size && size > 0 ? 0 : a;
            }
        }
        return 0;
    }

    std::uint64_t choose_lifetime() {
        const auto around = [&](std::uint64_t mean) { return 1 + rng_.next(mean); };
        switch (cfg_.lifetime_dist) {
            case LifetimeDistribution::Immediate: return 1;
            case LifetimeDistribution::Short: return around(cfg_.short_mean);
            case LifetimeDistribution::Medium: return around(cfg_.medium_mean);
            case LifetimeDistribution::Long: return around(cfg_.long_mean);
            case LifetimeDistribution::Mixed: {
                const double u = rng_.next01();
                return around(u < 0.5 ? cfg_.short_mean : u < 0.85 ? cfg_.medium_mean : cfg_.long_mean);
            }
            case LifetimeDistribution::Fixed: return cfg_.fixed_lifetime_steps;
            case LifetimeDistribution::PhaseBound:
                return (step_ < warmup_end_ ? warmup_end_ : step_ < cooldown_start_ ? cooldown_start_ : cfg_.operations) - step_;
            case LifetimeDistribution::CallerProvided:
                if (!cfg_.lifetime_sequence.empty()) return cfg_.lifetime_sequence[lifetimes_used_++ % cfg_.lifetime_sequence.size()];
                break;
            case LifetimeDistribution::Random: break;
        }
        return rng_.next_in(cfg_.lifetime_min, cfg_.lifetime_max);
    }

    void emit(TraceOperationType op, const Live& l) {
        TraceEntry e;
        e.seq = out_.entries.size(); e.step = step_; e.op = op; e.id = l.id; e.size = l.size; e.alignment = l.alignment;
        e.domain = cfg_.domain; e.worker = l.worker; e.tag = l.tag;
        out_.entries.push_back(e);
    }

    void allocate() {
        Live l;
        l.size = choose_size();
        l.alignment = choose_alignment(l.size);
        l.worker = static_cast<WorkerId>(rng_.next(cfg_.threads));
        if (l.worker / 2 < cfg_.producer_consumer_count) l.worker &= ~WorkerId{1};
        l.tag = static_cast<std::uint32_t>(rng_.next01() < 0.7 ? rng_.next(cfg_.hot_class_count) : cfg_.hot_class_count + rng_.next(cfg_.cold_class_count));
        if (!freed_.empty() && chance(cfg_.object_reuse_prob)) { l.id = freed_.back(); freed_.pop_back(); }
        else l.id = ++last_id_;
        const std::uint64_t lifetime = choose_lifetime(), number = ++allocations_;
        const std::uint64_t ends = lifetime > std::numeric_limits<std::uint64_t>::max() - step_ ? std::numeric_limits<std::uint64_t>::max() : step_ + lifetime;
        l.turn = { cfg_.free_order == FreeOrder::ByLifetime ? ends : cfg_.free_order == FreeOrder::Lifo ? ~number : number, number };
        emit(TraceOperationType::Allocate, l);
        live_bytes_ += l.size;
        if (cfg_.free_order != FreeOrder::Random) turns_.insert({ l.turn, live_.size() });
        live_.push_back(l);
    }

    void release() {
        const std::size_t at = cfg_.free_order == FreeOrder::Random ? static_cast<std::size_t>(rng_.next(live_.size())) : turns_.begin()->second;
        Live gone = live_[at];
        if (cfg_.free_order != FreeOrder::Random) {
            turns_.erase(turns_.begin());
            if (at + 1 != live_.size()) { turns_.erase({ live_.back().turn, live_.size() - 1 }); turns_.insert({ live_.back().turn, at }); }
        }
        live_[at] = live_.back(); live_.pop_back();
        live_bytes_ -= gone.size;
        if (cfg_.object_reuse_prob > 0.0) freed_.push_back(gone.id);
        if (gone.worker / 2 < cfg_.producer_consumer_count) gone.worker |= 1;   // the consumer of the pair
        emit(TraceOperationType::Free, gone);
    }

    void reallocate() {
        Live& l = live_[static_cast<std::size_t>(rng_.next(live_.size()))];
        std::size_t size = choose_size();
        if (rng_.next01() < 0.5) size = std::max(size, l.size);   // half of them do not shrink
        live_bytes_ += size - l.size;
        l.size = size; l.alignment = choose_alignment(size);
        emit(TraceOperationType::Reallocate, l);
    }

    const WorkloadConfig& cfg_;
    Trace& out_;
    detail::SplitMix64 rng_;
    std::uint64_t step_ = 0, warmup_end_ = 0, cooldown_start_ = 0, burst_ = 0;
    std::uint64_t live_bytes_ = 0, allocations_ = 0;
    AllocationId last_id_ = 0;
    std::vector<Live> live_;
    std::set<std::pair<std::pair<std::uint64_t, std::uint64_t>, std::size_t>> turns_;   // with the place in live_
    std::vector<AllocationId> freed_;
    std::vector<std::size_t> recent_;
    std::size_t recent_at_ = 0, sizes_used_ = 0, lifetimes_used_ = 0;
};

} // namespace

Error sanitize_workload_config(const WorkloadConfig& in, WorkloadConfig& out) {
    const Bounds bounds;
    WorkloadConfig c = in;
    for (double* f : { &c.warmup_fraction, &c.cooldown_fraction, &c.realloc_fraction, &c.alloc_free_ratio, &c.burstiness, &c.temporal_locality, &c.object_reuse_prob }) {
        if (std::isnan(*f)) return invalid("a fraction or ratio is not a number");
        *f = std::clamp(*f, 0.0, f == &c.alloc_free_ratio ? 4.0 : f == &c.realloc_fraction ? 0.9 : 1.0);
    }
    if (c.warmup_fraction + c.cooldown_fraction > 1.0) {   // the smaller one keeps its share
        if (c.warmup_fraction >= c.cooldown_fraction) c.warmup_fraction = 1.0 - c.cooldown_fraction;
        else c.cooldown_fraction = 1.0 - c.warmup_fraction;
    }
    if (c.operations == 0) c.operations = 1;
    if (c.operations > bounds.max_trace_entries / 2) return invalid("more operations than a trace may hold");
    if (c.live_target == 0) c.live_target = 256;
    c.live_target = std::min(c.live_target, c.operations);
    if (c.min_size == 0) c.min_size = 1;
    if (c.max_size < c.min_size) return invalid("max_size is smaller than min_size");
    if (c.max_size > bounds.max_allocation_size) return invalid("max_size exceeds the largest allocation size of the lab");
    if (c.hot_class_count == 0) c.hot_class_count = 8;
    if (c.cold_class_count == 0) c.cold_class_count = 4;
    if (c.cold_class_count > std::numeric_limits<std::uint32_t>::max() - c.hot_class_count) return invalid("too many classes");
    if (c.threads == 0) c.threads = 1;
    if (c.threads > bounds.max_threads) return invalid("too many threads");
    if (c.producer_consumer_count > c.threads / 2) return invalid("producer_consumer_count needs two threads for each pair");
    if (c.short_mean == 0) c.short_mean = 1;
    if (c.medium_mean == 0) c.medium_mean = 1;
    if (c.long_mean == 0) c.long_mean = 1;
    if (c.lifetime_max < c.lifetime_min) return invalid("lifetime_max is smaller than lifetime_min");
    for (std::size_t a : c.alignments) if (a != 0 && !is_power_of_two(a)) return invalid("an alignment is not a power of two");
    if (c.size_dist == SizeDistribution::MultiModal) {
        for (std::size_t p : c.multimodal_peaks) if (p < c.min_size || p > c.max_size) return invalid("a size peak lies outside min_size and max_size");
    }
    if (c.size_dist == SizeDistribution::Histogram) {
        std::uint64_t total = 0;
        for (std::uint64_t w : c.size_histogram) {
            if (w > std::numeric_limits<std::uint64_t>::max() - total) return invalid("the weights of the size histogram are too large");
            total += w;
        }
        if (total == 0) return invalid("the size histogram has no weights");
    }
    if (c.size_dist == SizeDistribution::CallerSequence) {
        if (c.size_sequence.empty()) return invalid("the size sequence is empty");
        for (std::size_t s : c.size_sequence) if (s > bounds.max_allocation_size) return invalid("a size of the sequence exceeds the largest allocation size of the lab");
    }
    out = std::move(c);
    return Error{};
}

Error generate_workload(const WorkloadConfig& config, Trace& out) {
    WorkloadConfig cfg;
    if (Error err = sanitize_workload_config(config, cfg)) return err;
    Trace trace;
    trace.seed = cfg.seed; trace.name = cfg.name;
    trace.entries.reserve(static_cast<std::size_t>(cfg.operations + (cfg.release_to_zero ? cfg.live_target : 0)));
    Generator(cfg, trace).run();
    if (Error err = validate_trace(trace)) return err;
    out = std::move(trace);
    return Error{};
}

std::string workload_config_to_string(const WorkloadConfig& c) {
    std::string s;
    const auto text = [&](const char* name) { if (!s.empty()) s += ','; s += name; s += '='; };
    const auto number = [&](const char* name, std::uint64_t v) { text(name); s += std::to_string(v); };
    const auto real = [&](const char* name, double v) {
        text(name);
        char buf[40];
        s.append(buf, std::to_chars(buf, buf + sizeof(buf), v).ptr);
    };
    const auto list = [&](const char* name, const auto& values) {
        if (values.empty()) return;
        text(name);
        for (std::size_t i = 0; i < values.size(); ++i) { if (i) s += '/'; s += std::to_string(values[i]); }
    };
    number("ops", c.operations); number("live", c.live_target);
    number("min", c.min_size); number("max", c.max_size); number("dist", static_cast<std::uint64_t>(c.size_dist));
    list("histogram", c.size_histogram); list("sizes", c.size_sequence); list("peaks", c.multimodal_peaks);
    number("align_dist", static_cast<std::uint64_t>(c.alignment_dist)); list("alignments", c.alignments);
    real("alloc_free", c.alloc_free_ratio); real("realloc", c.realloc_fraction); real("burstiness", c.burstiness);
    number("lifetime", static_cast<std::uint64_t>(c.lifetime_dist)); number("fixed_life", c.fixed_lifetime_steps);
    number("life_min", c.lifetime_min); number("life_max", c.lifetime_max);
    number("short", c.short_mean); number("medium", c.medium_mean); number("long", c.long_mean); list("lifetimes", c.lifetime_sequence);
    real("locality", c.temporal_locality); real("id_reuse", c.object_reuse_prob);
    number("hot", c.hot_class_count); number("cold", c.cold_class_count);
    number("threads", c.threads); number("pairs", c.producer_consumer_count); number("working_set", c.working_set_target);
    number("domain", static_cast<std::uint64_t>(c.domain)); number("free_order", static_cast<std::uint64_t>(c.free_order));
    real("warmup", c.warmup_fraction); real("cooldown", c.cooldown_fraction); number("release", c.release_to_zero);
    number("seed", c.seed);
    return s;
}

} // namespace allocator_lab
