// Allocator Lab 1.0.0
// Report generation, comparison engine, and explainability.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "allocator_lab/report.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>

#include "io.hpp"

namespace allocator_lab {
namespace {

// Text for machines and people alike: numbers never follow the locale of the program.
struct Text : std::ostringstream {
    Text() { imbue(std::locale::classic()); precision(10); }
};

// A value, or a label where the strategy cannot observe it: never a 0 that was not measured.
template <typename T>
struct Metric { bool observable; T value; const char* label = "unsupported"; };
template <typename T>
std::ostream& operator<<(std::ostream& os, const Metric<T>& m) { return m.observable ? os << m.value : os << m.label; }
constexpr const char* kJsonLabel = "\"unsupported\"";

std::string json_text(const std::string& s) { std::string out; detail::append_json(out, s); return out; }

std::string csv_text(const std::string& s) {
    if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
    std::string out = "\"";
    for (char c : s) { if (c == '"') out += '"'; out += c; }
    return out + '"';
}

} // namespace

ComparisonReport build_comparison(const std::vector<ExperimentResult>& results) {
    ComparisonReport report;
    for (const auto& r : results) {
        ComparisonEntry e;
        e.id = r.allocator_id; e.name = r.allocator_name; e.kind = r.kind;
        e.ops_per_sec = r.throughput.ops_per_sec();
        e.alloc_mean_ns = r.alloc_latency.mean;
        e.alloc_p95 = r.alloc_latency.p95;
        e.alloc_p99 = r.alloc_latency.p99;
        e.free_mean_ns = r.free_latency.mean;
        e.realloc_mean_ns = r.realloc_latency.mean;
        e.success = r.success_count; e.failure = r.failure_count;
        e.success_rate = (r.success_count + r.failure_count) > 0 ?
            static_cast<double>(r.success_count) / static_cast<double>(r.success_count + r.failure_count) : 0.0;
        e.peak_live_bytes = r.live.peak_live_bytes;
        e.peak_reserved = r.live.peak_reserved;
        e.internal_waste = r.accounting.total_granted_bytes > 0 ?
            static_cast<double>(r.accounting.total_granted_bytes - r.accounting.total_requested_bytes) /
            static_cast<double>(r.accounting.total_granted_bytes) : 0.0;
        e.external_fragmentation = r.fragmentation.external_fragmentation;
        e.reuse_rate = r.reuse.reuse_rate();
        e.retained_bytes = r.reuse.backing_retained_after_workload;
        e.trim_recovery = r.reuse.trim_recovery_bytes;
        e.growth_events = r.growth_events;
        e.internal_observable = r.fragmentation.internal_observable;
        e.external_observable = r.fragmentation.external_observable;
        e.backing_observable = r.fragmentation.backing_observable;
        report.entries.push_back(e);
    }
    return report;
}

Error check_weights(const std::vector<WeightDimension>& weights) {
    static constexpr const char* known[] = { "throughput", "p99", "latency", "memory_overhead", "fragmentation", "failure_resilience" };
    for (const auto& w : weights) {
        if (std::none_of(std::begin(known), std::end(known), [&](const char* k) { return w.name == k; }))
            return make_error(ErrorCode::invalid_argument, "unknown weight '" + w.name + "'");
        if (!std::isfinite(w.weight) || w.weight < 0.0) return make_error(ErrorCode::invalid_argument, "the weight of '" + w.name + "' must be a number of at least 0");
    }
    return Error{};
}

void apply_weighted_score(ComparisonReport& report) {
    double sum = 0.0;
    if (check_weights(report.weights).ok()) for (const auto& w : report.weights) sum += w.weight;
    report.has_weighted_score = sum > 0.0;
    for (auto& e : report.entries) { e.weighted_score = 0.0; e.has_weighted_score = report.has_weighted_score; }
    if (!report.has_weighted_score) return;
    // Each dimension is brought to [0,1] by the best entry first, so that a weight means
    // the same whatever the unit is. An entry without a measurement gets 0.
    const auto add = [&](const char* name, bool higher_is_better, auto&& value) {
        double weight = 0.0, best = 0.0;
        for (const auto& w : report.weights) if (w.name == name) weight += w.weight;
        if (weight == 0.0) return;
        for (const auto& e : report.entries) {
            const double v = value(e);
            if (v > 0.0 && (best == 0.0 || (higher_is_better ? v > best : v < best))) best = v;
        }
        if (best == 0.0) return;
        for (auto& e : report.entries) {
            const double v = value(e);
            if (v > 0.0) e.weighted_score += weight / sum * (higher_is_better ? v / best : best / v);
        }
    };
    add("throughput", true, [](const ComparisonEntry& e) { return e.ops_per_sec; });
    add("p99", false, [](const ComparisonEntry& e) { return e.alloc_p99; });
    add("latency", false, [](const ComparisonEntry& e) { return e.alloc_mean_ns; });
    add("memory_overhead", false, [](const ComparisonEntry& e) { return static_cast<double>(e.peak_reserved); });
    add("fragmentation", true, [](const ComparisonEntry& e) { return e.external_observable ? 1.0 - std::clamp(e.external_fragmentation, 0.0, 1.0) : 0.0; });
    add("failure_resilience", true, [](const ComparisonEntry& e) { return e.success_rate; });
}

std::string report_to_text(const ComparisonReport& report) {
    Text os;
    os << "Comparison Report\n";
    if (!report.workload_desc.empty()) os << "Workload: " << report.workload_desc << "\n";
    os << std::left << std::setw(16) << "allocator"
       << ' ' << std::setw(12) << "ops/s"
       << std::setw(10) << "mean_ns"
       << std::setw(9)  << "p95"
       << std::setw(9)  << "p99"
       << std::setw(10) << "free_ns"
       << std::setw(7)  << "succ%"
       << std::setw(12) << "pk_resv"
       << std::setw(12) << "waste%"
       << std::setw(12) << "extFrag";
    if (report.has_weighted_score) os << std::setw(10) << "score";
    os << "\n";
    for (const auto& e : report.entries) {
        os << std::left << std::setw(16) << e.name
           << ' ' << std::setw(12) << std::fixed << std::setprecision(1) << e.ops_per_sec
           << std::setw(10) << std::setprecision(1) << e.alloc_mean_ns
           << std::setw(9)  << e.alloc_p95
           << std::setw(9)  << e.alloc_p99
           << std::setw(10) << e.free_mean_ns
           << std::setw(7)  << std::setprecision(0) << (e.success_rate * 100.0)
           << std::setw(12) << Metric<std::uint64_t>{ e.backing_observable, e.peak_reserved }
           << std::setw(12) << std::setprecision(1) << Metric<double>{ e.internal_observable, e.internal_waste * 100.0 }
           << std::setw(12) << std::setprecision(3) << Metric<double>{ e.external_observable, e.external_fragmentation };
        if (report.has_weighted_score) os << std::setw(10) << std::setprecision(3) << e.weighted_score;
        os << "\n";
    }
    if (report.has_weighted_score) os << "\nWeighted scores are caller-configured; higher is better. Not a universal ranking.\n";
    return os.str();
}

std::string report_to_json(const ComparisonReport& report) {
    Text os;
    os << "{\n  \"workload\": " << json_text(report.workload_desc) << ",\n";
    os << "  \"weighted_score\": " << (report.has_weighted_score ? "true" : "false") << ",\n";
    os << "  \"entries\": [\n";
    for (std::size_t i = 0; i < report.entries.size(); ++i) {
        const auto& e = report.entries[i];
        os << "    { \"allocator\": " << json_text(e.name) << ", \"ops_per_sec\": " << e.ops_per_sec
           << ", \"alloc_mean_ns\": " << e.alloc_mean_ns << ", \"alloc_p95\": " << e.alloc_p95
           << ", \"alloc_p99\": " << e.alloc_p99 << ", \"free_mean_ns\": " << e.free_mean_ns
           << ", \"realloc_mean_ns\": " << e.realloc_mean_ns
           << ", \"success\": " << e.success << ", \"failure\": " << e.failure
           << ", \"success_rate\": " << e.success_rate
           << ", \"peak_live_bytes\": " << e.peak_live_bytes
           << ", \"peak_reserved\": " << Metric<std::uint64_t>{ e.backing_observable, e.peak_reserved, kJsonLabel }
           << ", \"internal_waste\": " << Metric<double>{ e.internal_observable, e.internal_waste, kJsonLabel }
           << ", \"external_fragmentation\": " << Metric<double>{ e.external_observable, e.external_fragmentation, kJsonLabel }
           << ", \"reuse_rate\": " << e.reuse_rate
           << ", \"retained_bytes\": " << Metric<std::uint64_t>{ e.backing_observable, e.retained_bytes, kJsonLabel }
           << ", \"growth_events\": " << e.growth_events
           << ", \"trim_recovery\": " << e.trim_recovery;
        if (e.has_weighted_score) os << ", \"score\": " << e.weighted_score;
        os << " }";
        if (i + 1 < report.entries.size()) os << ",";
        os << "\n";
    }
    os << "  ]\n}\n";
    return os.str();
}

std::string report_to_csv(const ComparisonReport& report) {
    Text os;
    os << "allocator,kind,ops_per_sec,alloc_mean_ns,alloc_p95,alloc_p99,free_mean_ns,realloc_mean_ns,success_rate,peak_live_bytes,peak_reserved,internal_waste,external_fragmentation,reuse_rate,retained_bytes,trim_recovery,growth_events" << (report.has_weighted_score ? ",score\n" : "\n");
    for (const auto& e : report.entries) {
        os << csv_text(e.name) << "," << static_cast<int>(e.kind) << "," << e.ops_per_sec
           << "," << e.alloc_mean_ns << "," << e.alloc_p95 << "," << e.alloc_p99
           << "," << e.free_mean_ns << "," << e.realloc_mean_ns << "," << e.success_rate
           << "," << e.peak_live_bytes << "," << Metric<std::uint64_t>{ e.backing_observable, e.peak_reserved }
           << "," << Metric<double>{ e.internal_observable, e.internal_waste }
           << "," << Metric<double>{ e.external_observable, e.external_fragmentation } << "," << e.reuse_rate
           << "," << Metric<std::uint64_t>{ e.backing_observable, e.retained_bytes }
           << "," << e.trim_recovery << "," << e.growth_events;
        if (report.has_weighted_score) os << "," << e.weighted_score;
        os << "\n";
    }
    return os.str();
}

std::string result_to_text(const ExperimentResult& r) {
    const FragmentationMetrics& f = r.fragmentation;
    Text os;
    os << "Allocator: " << r.allocator_name << " (id " << r.allocator_id << ")\n";
    os << "  ops=" << r.operations << " success=" << r.success_count << " failure=" << r.failure_count << " skipped=" << r.skipped_count << " seed=" << r.seed << "\n";
    if (!r.error.ok()) os << "  not completed: " << r.error.message << "\n";
    if (r.payload_errors != 0) os << "  damaged payloads: " << r.payload_errors << "\n";
    os << "  alloc latency ns: mean=" << r.alloc_latency.mean << " p50=" << r.alloc_latency.p50 << " p90=" << r.alloc_latency.p90 << " p95=" << r.alloc_latency.p95 << " p99=" << r.alloc_latency.p99 << " max=" << r.alloc_latency.max << "\n";
    os << "  free  latency ns: mean=" << r.free_latency.mean << " p95=" << r.free_latency.p95 << " p99=" << r.free_latency.p99 << "\n";
    os << "  realloc latency ns: mean=" << r.realloc_latency.mean << " p95=" << r.realloc_latency.p95 << " p99=" << r.realloc_latency.p99 << "\n";
    os << "  throughput: " << r.throughput.ops_per_sec() << " ops/s, " << r.throughput.allocs_per_sec() << " alloc/s\n";
    os << "  live: count=" << r.live.live_count << " bytes=" << r.live.live_bytes << " peak=" << r.live.peak_live_bytes << " reserved=" << Metric<std::uint64_t>{ f.backing_observable, r.live.reserved } << "\n";
    os << "  internal_waste=" << Metric<std::uint64_t>{ f.internal_observable, r.accounting.internal_waste } << " external_frag=" << Metric<double>{ f.external_observable, f.external_fragmentation } << "\n";
    os << "  reuse_rate=" << r.reuse.reuse_rate() << " retained=" << Metric<std::uint64_t>{ f.backing_observable, r.reuse.backing_retained_after_workload } << "\n";
    os << "  elapsed=" << r.elapsed_ns << " ns\n";
    return os.str();
}

std::string result_to_json(const ExperimentResult& r) {
    const FragmentationMetrics& f = r.fragmentation;
    Text os;
    os << "{ \"allocator\": " << json_text(r.allocator_name) << ", \"error\": " << json_text(r.error.message) << ", \"ops\": " << r.operations
       << ", \"success\": " << r.success_count << ", \"failure\": " << r.failure_count
       << ", \"skipped\": " << r.skipped_count << ", \"payload_errors\": " << r.payload_errors
       << ", \"alloc_mean_ns\": " << r.alloc_latency.mean << ", \"alloc_p99\": " << r.alloc_latency.p99
       << ", \"free_mean_ns\": " << r.free_latency.mean << ", \"realloc_mean_ns\": " << r.realloc_latency.mean
       << ", \"ops_per_sec\": " << r.throughput.ops_per_sec()
       << ", \"peak_live_bytes\": " << r.live.peak_live_bytes << ", \"peak_reserved\": " << Metric<std::uint64_t>{ f.backing_observable, r.live.peak_reserved, kJsonLabel }
       << ", \"internal_waste\": " << Metric<std::uint64_t>{ f.internal_observable, r.accounting.internal_waste, kJsonLabel }
       << ", \"external_frag\": " << Metric<double>{ f.external_observable, f.external_fragmentation, kJsonLabel }
       << ", \"reuse_rate\": " << r.reuse.reuse_rate() << " }\n";
    return os.str();
}

std::string result_to_csv_header() {
    return "allocator,operations,success,failure,ops_per_sec,alloc_mean_ns,alloc_p95,alloc_p99,free_mean_ns,realloc_mean_ns,peak_live_bytes,peak_reserved,internal_waste,external_frag,reuse_rate,retained_bytes,elapsed_ns\n";
}

std::string result_to_csv_row(const ExperimentResult& r) {
    const FragmentationMetrics& f = r.fragmentation;
    Text os;
    os << csv_text(r.allocator_name) << "," << r.operations << "," << r.success_count << "," << r.failure_count
       << "," << r.throughput.ops_per_sec() << "," << r.alloc_latency.mean << "," << r.alloc_latency.p95
       << "," << r.alloc_latency.p99 << "," << r.free_latency.mean << "," << r.realloc_latency.mean
       << "," << r.live.peak_live_bytes << "," << Metric<std::uint64_t>{ f.backing_observable, r.live.peak_reserved }
       << "," << Metric<std::uint64_t>{ f.internal_observable, r.accounting.internal_waste }
       << "," << Metric<double>{ f.external_observable, f.external_fragmentation } << "," << r.reuse.reuse_rate()
       << "," << Metric<std::uint64_t>{ f.backing_observable, r.reuse.backing_retained_after_workload } << "," << r.elapsed_ns << "\n";
    return os.str();
}

std::string explain_comparison(const std::vector<ExperimentResult>& results, const std::string& workload_desc) {
    Text os;
    os << "Explanation (measured facts + heuristic interpretation)\n";
    os << "Workload: " << workload_desc << "\n\n";
    if (results.empty()) { os << "No results.\n"; return os.str(); }
    os << "Measured facts (correlation, not causal claims):\n";
    // A strategy that measured nothing is not the best one.
    const auto fact = [&](const char* what, bool highest, const char* unit, auto&& value) {
        const ExperimentResult* best = nullptr;
        for (const auto& r : results) {
            const double v = value(r);
            if (v > 0.0 && (!best || (highest ? v > value(*best) : v < value(*best)))) best = &r;
        }
        os << "  " << what << ": ";
        if (best) os << best->allocator_name << " (" << value(*best) << " " << unit << ")\n";
        else os << "not measured\n";
    };
    fact("highest throughput", true, "ops/s", [](const ExperimentResult& r) { return r.throughput.ops_per_sec(); });
    fact("best p99 alloc latency", false, "ns", [](const ExperimentResult& r) { return r.alloc_latency.p99; });
    fact("lowest peak reserved", false, "bytes", [](const ExperimentResult& r) { return static_cast<double>(r.live.peak_reserved); });
    os << "\n";
    os << "Heuristic interpretation (not universal, workload-dependent):\n";
    for (const auto& r : results) {
        os << "  - " << r.allocator_name << ": ";
        if (r.accounting.internal_waste > 0) os << "rounds sizes up (internal waste " << r.accounting.internal_waste << " B); ";
        if (r.reuse.backing_retained_after_workload > r.live.peak_live_bytes) os << "retains backing after workload; ";
        if (r.capabilities.allows_per_object_free == false) os << "no per-object free (arena-like semantics); ";
        if (r.fragmentation.external_fragmentation > 0.5) os << "high external fragmentation; ";
        if (r.failure_count > 0) os << r.failure_count << " operations failed; ";
        os << "\n";
    }
    os << "\nSemantic caveats: arena/bump allocators do not free individual objects; pools retain backing; CUDA/pinned backends have host-side setup cost. Compare only within the same memory domain and policy set.\n";
    return os.str();
}

Error write_text_file(const std::filesystem::path& path, const std::string& content) {
    return detail::write_file(path, content);
}

} // namespace allocator_lab
