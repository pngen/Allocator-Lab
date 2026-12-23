// Allocator Lab 1.0.0
// Experiment runner implementation.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "allocator_lab/experiment.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include "allocator_lab/config.hpp"
#include "allocator_lab/identity.hpp"

namespace allocator_lab {
namespace {

using Counter = std::atomic<std::uint64_t>;
constexpr std::size_t kMaxSnapshots = 65536;

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void count(Counter& c, std::uint64_t n = 1) { c.fetch_add(n, std::memory_order_relaxed); }

// A deterministic pattern that belongs to one logical allocation.
class Pattern {
public:
    explicit Pattern(std::uint64_t id) : state_(id * 0x9E3779B97F4A7C15ULL + 0x12345678) {}
    std::uint8_t next() { state_ = state_ * 6364136223846793005ULL + 1442695040888963407ULL; return static_cast<std::uint8_t>(state_ >> 56); }
private:
    std::uint64_t state_;
};

void write_pattern(void* p, std::size_t size, std::uint64_t id) {
    Pattern pattern(id);
    for (std::uint8_t* b = static_cast<std::uint8_t*>(p); size-- > 0;) *b++ = pattern.next();
}

bool verify_pattern(const void* p, std::size_t size, std::uint64_t id) {
    Pattern pattern(id);
    for (const std::uint8_t* b = static_cast<const std::uint8_t*>(p); size-- > 0;) if (*b++ != pattern.next()) return false;
    return true;
}

// Patterns are written from the host, so only into memory the host can address.
bool host_addressable(const AllocatorCapabilities& c) {
    return std::find(c.domains.begin(), c.domains.end(), MemoryDomain::Device) == c.domains.end();
}

// One logical allocation of the trace.
struct Slot {
    AllocationId id = 0;                    // in the trace
    AllocationId handle = 0;
    void* address = nullptr;
    std::size_t size = 0;
    std::uint64_t era = 0;                  // live only in the era in which it was allocated
    bool live = false;
    bool failed = false;                    // the last allocation did not succeed
    bool shared = false;                    // several workers operate on it
    std::uint32_t operations = 0;
    WorkerId worker = 0;
    std::atomic<std::uint32_t> done{0};     // operations that took place, if shared
};

struct Step { std::uint32_t slot = 0, turn = 0; };

struct Worker {
    WorkerId id = 0;
    std::vector<std::uint64_t> entries;     // for more than one worker
    LatencyCollector alloc, free, realloc;
    // Read by other workers for a snapshot.
    Counter operations{0}, successes{0}, failures{0}, skipped{0}, capacity{0}, payload_errors{0}, inside_ns{0};
    Counter timed_other{0}, bytes_allocated{0}, bytes_freed{0};
    Counter timed_allocs{0}, timed_frees{0}, timed_reallocs{0};
};

class Experiment {
public:
    Experiment(AllocatorStrategy& a, const Trace& trace, const ExperimentConfig& config, std::uint32_t threads, bool wall, BuildProvenance provenance)
        : a_(a), caps_(a.capabilities()), trace_(trace), config_(config), wall_(wall),
          touch_(config.verify_payload && host_addressable(caps_)) {
        static IdGenerator ids;
        result_.experiment_id = ids.next();
        result_.allocator_id = a.id(); result_.allocator_name = a.name(); result_.kind = a.kind();
        result_.capabilities = caps_; result_.seed = trace.seed;
        result_.provenance = std::move(provenance);
        if (result_.provenance.seed == 0) result_.provenance.seed = trace.seed;
        const std::uint64_t raw = config.collect_raw_latency ? config.max_raw_samples : 0;
        for (std::uint32_t t = 0; t < threads; ++t) {
            workers_.push_back(std::make_unique<Worker>());
            Worker& w = *workers_.back();
            w.id = t;
            w.alloc = w.free = w.realloc = LatencyCollector(raw);
        }
    }

    ExperimentResult run() {
        event(EventType::ExperimentStarted, 0, 0, result_.allocator_name);
        prepare();
        const std::uint64_t passes = std::max<std::uint64_t>(config_.iterations, 1);
        for (std::uint64_t pass = 0; pass < passes && result_.error.ok(); ++pass) {
            if (pass != 0) give_back_live();
            warmup_ = pass == 0 ? std::min<std::uint64_t>(config_.warmup_ops, trace_.entry_count()) : 0;
            before_ = pass * trace_.entry_count();
            one_pass();
            check_live(*workers_.front(), trace_.entry_count());
        }
        finish();
        event(result_.error.ok() ? EventType::ExperimentCompleted : EventType::ExperimentFailed, trace_.entry_count(), 0,
              result_.error.ok() ? result_.allocator_name : result_.error.message);
        return std::move(result_);
    }

private:
    void event(EventType type, std::uint64_t step, WorkerId worker, std::string message) {
        if (config_.events) config_.events->emit(type, step, worker, std::move(message));
    }

    void prepare() {
        const std::size_t n = trace_.entry_count();
        std::unordered_map<AllocationId, std::uint32_t> known;
        steps_.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const TraceEntry& e = trace_.entries[i];
            phased_ |= e.op == TraceOperationType::Barrier || e.op == TraceOperationType::Reset;
            if (concerns_allocation(e)) steps_[i].slot = known.try_emplace(e.id, static_cast<std::uint32_t>(known.size())).first->second;
            if (workers_.size() > 1) workers_[e.worker % workers_.size()]->entries.push_back(i);
        }
        phased_ = workers_.size() > 1 && (phased_ || config_.warmup_ops != 0);
        slots_ = std::vector<Slot>(known.size());
        for (const auto& kv : known) slots_[kv.second].id = kv.first;
        for (std::size_t i = 0; i < n && workers_.size() > 1; ++i) {
            const TraceEntry& e = trace_.entries[i];
            if (!concerns_allocation(e)) continue;
            Slot& s = slots_[steps_[i].slot];
            const WorkerId worker = static_cast<WorkerId>(e.worker % workers_.size());
            if (s.operations != 0 && s.worker != worker) s.shared = true;
            s.worker = worker;
            steps_[i].turn = s.operations++;
        }
        if (config_.capture) *config_.capture = trace_;
    }

    static bool concerns_allocation(const TraceEntry& e) {
        return e.op == TraceOperationType::Allocate || e.op == TraceOperationType::Free || e.op == TraceOperationType::Reallocate;
    }

    void one_pass() {
        done_ = 0; stage_ = 0;
        for (Slot& s : slots_) s.done.store(0, std::memory_order_relaxed);
        // Only outcomes of this pass are recorded, none that the trace came with.
        if (config_.capture) for (TraceEntry& e : config_.capture->entries) { e.has_status = e.status_success = false; e.error_code = 0; }
        const std::uint64_t start = now_ns();
        started_.store(start);
        if (workers_.size() == 1) work(*workers_.front(), trace_.entry_count(), [](std::uint64_t i) { return i; });
        else if (!in_threads()) return;
        std::uint64_t waited = 0;
        if (config_.sync_after_run) {
            const std::uint64_t t0 = now_ns();
            try { if (Error e = a_.sync()) result_.error = e; }
            catch (const std::exception& e) { result_.error = make_error(ErrorCode::operation_failed, e.what()); }
            waited = now_ns() - t0;
        }
        if (warmup_ >= trace_.entry_count()) return;   // nothing was measured
        if (wall_) elapsed_ += now_ns() - started_.load();
        else elapsed_ += waited;   // the calls themselves are added in total_elapsed()
    }

    // All workers start together, or none when a thread cannot be made.
    bool in_threads() {
        std::atomic<int> gate{0};
        std::vector<std::thread> threads;
        try {
            threads.reserve(workers_.size());
            for (auto& w : workers_) {
                threads.emplace_back([this, &gate, worker = w.get()] {
                    gate.wait(0);
                    if (gate.load() == 1) work(*worker, worker->entries.size(), [worker](std::uint64_t i) { return worker->entries[static_cast<std::size_t>(i)]; });
                });
            }
            started_.store(now_ns());
            gate.store(1);
        } catch (const std::exception& e) {
            gate.store(2);
            result_.error = make_error(ErrorCode::operation_failed, std::string("cannot start the workers: ") + e.what());
        }
        gate.notify_all();
        for (std::thread& t : threads) t.join();
        return result_.error.ok();
    }

    template <typename Index>
    void work(Worker& w, std::uint64_t n, Index&& index) {
        std::uint64_t gate = 0, seen = 0;   // entries that must be over before the next one starts
        for (std::uint64_t k = 0; k < n; ++k) {
            const std::uint64_t i = index(k);
            const TraceEntry& e = trace_.entries[static_cast<std::size_t>(i)];
            Slot* s = concerns_allocation(e) ? &slots_[steps_[static_cast<std::size_t>(i)].slot] : nullptr;
            if (phased_) {
                for (; seen <= i; ++seen) {
                    const TraceOperationType op = trace_.entries[static_cast<std::size_t>(seen)].op;
                    const bool alone = op == TraceOperationType::Barrier || op == TraceOperationType::Reset;
                    if (seen == warmup_) gate = std::max(gate, seen);
                    if (seen != 0 && separates(seen - 1)) gate = seen;
                    if (alone) gate = seen;
                }
                wait_for(done_, gate);
            }
            if (!phased_ && warmup_ != 0 && i == warmup_) started_.store(now_ns());   // one worker: the warm-up is over
            if (s && s->shared) wait_for(s->done, steps_[static_cast<std::size_t>(i)].turn);
            perform(w, i, e, s);
            count(w.operations);
            if (s && s->shared) { s->done.fetch_add(1); s->done.notify_all(); }
            if (phased_) {
                if (i < warmup_) started_.store(now_ns());   // before anybody goes on past the warm-up
                done_.fetch_add(1);
                done_.notify_all();
            }
            if (config_.snapshot_interval != 0 && i >= warmup_) snapshot(w, i);
        }
    }

    bool separates(std::uint64_t i) const {
        const TraceOperationType op = trace_.entries[static_cast<std::size_t>(i)].op;
        return op == TraceOperationType::Barrier || op == TraceOperationType::Reset;
    }

    template <typename T>
    static void wait_for(const std::atomic<T>& value, T at_least) {
        for (T v = value.load(); v < at_least; v = value.load()) value.wait(v);
    }

    // The outcome of one entry. Nothing thrown by a strategy leaves this function.
    void perform(Worker& w, std::uint64_t i, const TraceEntry& e, Slot* s) noexcept {
        const bool timed = i >= warmup_;
        Error error;
        bool attempted = true;
        try {
            switch (e.op) {
                case TraceOperationType::Allocate: error = allocate(w, i, e, *s, timed); break;
                case TraceOperationType::Free: error = free(w, i, e, *s, timed, attempted); break;
                case TraceOperationType::Reallocate: error = reallocate(w, i, e, *s, timed, attempted); break;
                case TraceOperationType::Trim: error = maintain(w, timed, attempted, caps_.supports_trim, [&] { return a_.trim(); }); break;
                case TraceOperationType::Reset:
                    check_live(w, i);
                    if (!caps_.supports_reset) give_back_live();
                    error = maintain(w, timed, attempted, caps_.supports_reset, [&] { return a_.reset(); });
                    ++era_;   // nothing of the trace survives a reset
                    break;
                default: return;   // a barrier or marker calls nothing
            }
            if (!attempted) { count(w.skipped); return; }
            if (error.ok()) count(w.successes);
            else {
                count(w.failures);
                if (error.code == ErrorCode::capacity_exceeded || error.code == ErrorCode::out_of_memory) count(w.capacity);
                const EventType type = e.op == TraceOperationType::Free ? EventType::FreeFailed : e.op == TraceOperationType::Reallocate ? EventType::ReallocFailed : EventType::AllocationFailed;
                if (concerns_allocation(e)) event(type, i, w.id, std::string(error.code_name()) + ": " + error.message);
            }
            record(i, error.code);
        } catch (...) {
            // The strategy threw instead of answering, or there is no memory for the record.
            count(w.failures);
            if (e.op == TraceOperationType::Allocate) { s->live = false; s->failed = true; }
            record(i, ErrorCode::operation_failed);
        }
    }

    void record(std::uint64_t i, ErrorCode code) noexcept {
        if (!config_.capture) return;
        TraceEntry& out = config_.capture->entries[static_cast<std::size_t>(i)];
        out.has_status = true; out.status_success = code == ErrorCode::none; out.error_code = static_cast<std::uint16_t>(code);
    }

    bool is_live(const Slot& s) const { return s.live && s.era == era_; }

    static AllocationRequest request(const TraceEntry& e) {
        AllocationRequest r;
        r.size = static_cast<std::size_t>(e.size); r.alignment = static_cast<std::size_t>(e.alignment);
        r.domain = e.domain; r.tag = e.tag;
        return r;
    }

    // Latency covers the allocator call alone, never the pattern work around it.
    template <typename F>
    auto measure(Worker& w, bool timed, std::uint64_t& spent, F&& call) {
        const std::uint64_t t0 = now_ns();
        auto r = call();
        spent = now_ns() - t0;
        if (timed) count(w.inside_ns, spent);
        return r;
    }

    bool check_payload(Worker& w, std::uint64_t i, AllocationId id, const void* p, std::size_t size) {
        if (!touch_ || verify_pattern(p, size, id)) return true;
        // The payload changed while the allocation was live: a failure of the run.
        count(w.payload_errors); count(w.failures);
        event(EventType::InvariantFailed, i, w.id, "the payload of allocation " + std::to_string(id) + " changed");
        return false;
    }

    // Allocations that no free of the trace ends: before a reset and at the end of a pass,
    // while no other entry runs.
    void check_live(Worker& w, std::uint64_t i) {
        if (touch_) for (const Slot& s : slots_) if (is_live(s)) check_payload(w, i, s.id, s.address, s.size);
    }

    Error allocate(Worker& w, std::uint64_t, const TraceEntry& e, Slot& s, bool timed) {
        if (is_live(s)) return make_error(ErrorCode::already_live, "the trace allocates an id that is live");
        std::uint64_t spent = 0;
        AllocationResult r = measure(w, timed, spent, [&] { return a_.allocate(request(e)); });
        s.failed = !r.error.ok(); s.live = r.error.ok(); s.era = era_;
        if (!r.error.ok()) return r.error;
        s.handle = r.id; s.address = r.address; s.size = r.size;
        if (touch_) write_pattern(r.address, r.size, e.id);
        if (timed) { w.alloc.add(spent); count(w.timed_allocs); count(w.bytes_allocated, r.size); }
        return Error{};
    }

    // An operation on an allocation that is not there: the consequence of a failure, or a
    // trace that is not valid.
    static Error missing(const Slot& s, bool& attempted) {
        attempted = !s.failed;
        return make_error(ErrorCode::invalid_handle, "the trace names an allocation that is not live");
    }

    Error free(Worker& w, std::uint64_t i, const TraceEntry& e, Slot& s, bool timed, bool& attempted) {
        if (!is_live(s)) return missing(s, attempted);
        check_payload(w, i, e.id, s.address, s.size);
        s.live = false;
        if (!caps_.supports_free) { attempted = false; return Error{}; }
        std::uint64_t spent = 0;
        Error error = measure(w, timed, spent, [&] { return a_.free(s.handle); });
        if (error.ok() && timed) { w.free.add(spent); count(w.timed_frees); count(w.bytes_freed, s.size); }
        return error;
    }

    Error reallocate(Worker& w, std::uint64_t i, const TraceEntry& e, Slot& s, bool timed, bool& attempted) {
        if (!is_live(s)) return missing(s, attempted);
        if (!caps_.supports_reallocate) { attempted = false; return Error{}; }
        const bool intact = check_payload(w, i, e.id, s.address, s.size);
        std::uint64_t spent = 0;
        AllocationResult r = measure(w, timed, spent, [&] { return a_.reallocate(s.handle, request(e)); });
        if (!r.error.ok()) return r.error;   // the allocation is as it was
        const std::size_t before = std::exchange(s.size, r.size);
        s.handle = r.id; s.address = r.address;
        if (intact) check_payload(w, i, e.id, r.address, std::min(before, r.size));   // the content came along
        if (touch_) write_pattern(r.address, r.size, e.id);
        if (timed) { w.realloc.add(spent); count(w.timed_reallocs); count(w.bytes_allocated, r.size); count(w.bytes_freed, before); }
        return Error{};
    }

    template <typename F>
    Error maintain(Worker& w, bool timed, bool& attempted, bool supported, F&& call) {
        if (!supported) { attempted = false; return Error{}; }
        std::uint64_t spent = 0;
        Error error = measure(w, timed, spent, std::forward<F>(call));
        if (error.ok() && timed) count(w.timed_other);
        return error;
    }

    // Between passes, and for a reset the strategy does not have: outside the measurement.
    void give_back_live() {
        const bool all_at_once = !caps_.supports_free && caps_.supports_reset;
        if (all_at_once) (void)a_.reset();
        for (Slot& s : slots_) {
            if (is_live(s) && caps_.supports_free) (void)a_.free(s.handle);
            s.live = s.failed = false;
        }
    }

    ThroughputSummary throughput(std::uint64_t elapsed) const {
        ThroughputSummary t;
        for (const auto& w : workers_) {
            t.allocations += w->timed_allocs; t.frees += w->timed_frees; t.reallocations += w->timed_reallocs;
            t.operations += w->timed_allocs + w->timed_frees + w->timed_reallocs + w->timed_other;
            t.bytes_allocated += w->bytes_allocated; t.bytes_freed += w->bytes_freed;
        }
        t.elapsed_seconds = static_cast<double>(elapsed) / 1e9;
        return t;
    }

    std::uint64_t total(Counter Worker::* counter) const {
        std::uint64_t n = 0;
        for (const auto& w : workers_) n += (*w).*counter;
        return n;
    }

    void snapshot(Worker& w, std::uint64_t i) noexcept {
        const std::uint64_t n = stage_.fetch_add(1) + 1;
        if (n % config_.snapshot_interval != 0) return;
        try {
            const AllocatorStatistics st = a_.statistics();
            ExperimentSnapshot s;
            s.experiment_id = result_.experiment_id; s.allocator_id = result_.allocator_id; s.allocator_name = result_.allocator_name;
            s.allocator_config = result_.provenance.allocator_config;
            s.step = before_ + warmup_ + n; s.seed = trace_.seed;
            s.live = st.live; s.fragmentation = st.fragmentation; s.accounting = st.accounting; s.reuse = st.reuse;
            s.success_count = total(&Worker::successes); s.failure_count = total(&Worker::failures); s.capacity_reached_count = total(&Worker::capacity);
            s.throughput = throughput(wall_ ? elapsed_ + now_ns() - started_.load() : elapsed_ + total(&Worker::inside_ns));
            s.trace_position = std::to_string(i);
            s.capabilities = caps_; s.provenance = result_.provenance;
            {
                std::lock_guard lock(snapshots_mutex_);
                if (result_.snapshots.size() >= kMaxSnapshots) return;
                s.snapshot_id = result_.snapshots.size() + 1;
                result_.snapshots.push_back(std::move(s));
            }
            event(EventType::FragmentationSample, i, w.id, "external fragmentation " +
                  (st.fragmentation.external_observable ? std::to_string(st.fragmentation.external_fragmentation) : std::string("unsupported")));
        } catch (...) { /* a run without this sample is still valid */ }
    }

    void finish() {
        const AllocatorStatistics st = a_.statistics();
        result_.live = st.live; result_.accounting = st.accounting; result_.fragmentation = st.fragmentation; result_.reuse = st.reuse;
        result_.growth_events = st.growth_events; result_.split_count = st.split_count; result_.merge_count = st.merge_count;
        result_.search_depth_total = st.search_depth_total;
        result_.operations = total(&Worker::operations);
        result_.success_count = total(&Worker::successes); result_.failure_count = total(&Worker::failures);
        result_.skipped_count = total(&Worker::skipped); result_.capacity_reached_count = total(&Worker::capacity);
        result_.payload_errors = total(&Worker::payload_errors);
        result_.elapsed_ns = wall_ ? elapsed_ : elapsed_ + total(&Worker::inside_ns);
        result_.throughput = throughput(result_.elapsed_ns);
        for (const auto& w : workers_) {
            WorkerResult r;
            r.worker = w->id; r.ops = w->operations; r.successes = w->successes; r.failures = w->failures; r.skipped = w->skipped;
            r.alloc_latency = w->alloc.summary(); r.free_latency = w->free.summary(); r.realloc_latency = w->realloc.summary();
            r.elapsed_ns = static_cast<double>(w->inside_ns);
            result_.workers.push_back(r);
        }
        Worker& all = *workers_.front();
        for (std::size_t t = 1; t < workers_.size(); ++t) {
            all.alloc.merge(workers_[t]->alloc); all.free.merge(workers_[t]->free); all.realloc.merge(workers_[t]->realloc);
        }
        result_.alloc_latency = all.alloc.summary(); result_.free_latency = all.free.summary(); result_.realloc_latency = all.realloc.summary();
    }

    AllocatorStrategy& a_;
    const AllocatorCapabilities caps_;
    const Trace& trace_;
    const ExperimentConfig& config_;
    const bool wall_, touch_;
    ExperimentResult result_;
    std::vector<std::unique_ptr<Worker>> workers_;
    std::vector<Slot> slots_;
    std::vector<Step> steps_;
    bool phased_ = false;            // the workers wait for each other at some entries
    std::uint64_t before_ = 0;       // entries of the passes before this one
    std::uint64_t warmup_ = 0;       // entries of this pass that are not measured
    std::uint64_t era_ = 0;          // changed by a reset, while no other entry runs
    std::uint64_t elapsed_ = 0;
    Counter done_{0}, stage_{0}, started_{0};
    std::mutex snapshots_mutex_;
};

ExperimentResult refused(const AllocatorStrategy& a, const Trace& trace, BuildProvenance provenance, ErrorCode code, const char* why) {
    ExperimentResult r;
    r.error = make_error(code, why);
    r.allocator_id = a.id(); r.allocator_name = a.name(); r.kind = a.kind(); r.capabilities = a.capabilities();
    r.seed = trace.seed; r.provenance = std::move(provenance);
    return r;
}

} // namespace

ExperimentResult run_replay(AllocatorStrategy& allocator, const Trace& trace, const ExperimentConfig& config, BuildProvenance provenance) {
    if (config.threads > 1) return refused(allocator, trace, std::move(provenance), ErrorCode::invalid_config, "a replay is sequential; run_concurrent takes several threads");
    return Experiment(allocator, trace, config, 1, false, std::move(provenance)).run();
}

ExperimentResult run_concurrent(AllocatorStrategy& allocator, const Trace& trace, const ExperimentConfig& config, std::uint32_t threads,
                                BuildProvenance provenance) {
    const AllocatorCapabilities& c = allocator.capabilities();
    if (threads > Bounds{}.max_threads) return refused(allocator, trace, std::move(provenance), ErrorCode::invalid_config, "too many threads");
    if (threads > 1 && (!c.is_thread_safe || c.is_single_thread_only))
        return refused(allocator, trace, std::move(provenance), ErrorCode::concurrency_violation, "the strategy is not thread-safe");
    return Experiment(allocator, trace, config, std::max(threads, 1u), true, std::move(provenance)).run();
}

} // namespace allocator_lab
