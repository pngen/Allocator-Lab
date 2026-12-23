#pragma once

// Allocator Lab 1.0.0
// Experiment config, result, and runner surface.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <cstdint>
#include <string>
#include <vector>

#include "allocator_lab/types.hpp"
#include "allocator_lab/metrics.hpp"
#include "allocator_lab/snapshot.hpp"
#include "allocator_lab/capabilities.hpp"
#include "allocator_lab/provenance.hpp"
#include "allocator_lab/trace.hpp"
#include "allocator_lab/events.hpp"
#include "allocator_lab/allocator.hpp"

namespace allocator_lab {

/// Configuration for running a trace against an allocator.
struct ExperimentConfig {
    // The first operations run, and count in no latency and no throughput.
    std::uint64_t warmup_ops = 0;
    // Replay the trace this many times. What one pass leaves live is given back before the
    // next, outside the measurement.
    std::uint64_t iterations = 1;
    // Snapshot after every N entries that follow the warm-up (0 = none, at most 65536).
    std::uint64_t snapshot_interval = 0;
    bool collect_raw_latency = true;     // false: percentiles are estimates of the histogram
    std::uint64_t max_raw_samples = 4ull * 1024 * 1024;
    bool verify_payload = false;         // fill + verify deterministic patterns
    std::uint32_t threads = 1;           // for run_replay, which refuses any other number
    bool sync_after_run = true;          // wait for submitted work before the clock stops
    EventLog* events = nullptr;          // receives start, end, failures and samples
    Trace* capture = nullptr;            // receives the trace with the outcome of each operation
};

/// Per-worker aggregate outcome.
struct WorkerResult {
    WorkerId worker = 0;
    std::uint64_t ops = 0;
    std::uint64_t successes = 0;
    std::uint64_t failures = 0;
    std::uint64_t skipped = 0;
    LatencySummary alloc_latency;
    LatencySummary free_latency;
    LatencySummary realloc_latency;
    double elapsed_ns = 0.0;             // time spent inside the allocator
};

/// The measured outcome of running a workload against one allocator.
///
/// Every call of the allocator is a success or a failure. Skipped operations were not
/// attempted: the strategy does not support them, or the allocation they concern had
/// failed. Latencies are those of successful calls after the warm-up; throughput counts
/// the same calls.
struct ExperimentResult {
    Error error;                         // set when the experiment did not run or not to its end
    ExperimentId experiment_id = 0;
    AllocatorId allocator_id = 0;
    std::string allocator_name;
    AllocatorKind kind = AllocatorKind::System;
    AllocatorCapabilities capabilities;
    std::uint64_t operations = 0;        // trace entries replayed, in all iterations
    std::uint64_t seed = 0;
    std::uint64_t success_count = 0;
    std::uint64_t failure_count = 0;     // failed calls and damaged payloads
    std::uint64_t skipped_count = 0;
    std::uint64_t capacity_reached_count = 0;   // failures for lack of capacity or memory
    std::uint64_t payload_errors = 0;    // payloads that changed while they were live
    std::uint64_t growth_events = 0;
    std::uint64_t split_count = 0;
    std::uint64_t merge_count = 0;
    std::uint64_t search_depth_total = 0;
    LiveState live;
    AccountingCounters accounting;
    FragmentationMetrics fragmentation;
    ReuseMetrics reuse;
    LatencySummary alloc_latency;
    LatencySummary free_latency;
    LatencySummary realloc_latency;
    ThroughputSummary throughput;
    // run_replay: the time inside the allocator. run_concurrent: the time from the common
    // start of the workers to the end of the last one.
    std::uint64_t elapsed_ns = 0;
    std::vector<ExperimentSnapshot> snapshots;
    std::vector<WorkerResult> workers;
    BuildProvenance provenance;
};

/// Run a trace against an allocator as a strictly-sequential, deterministic
/// replay (threads must be 1). Measures latency/throughput and records snapshots.
ExperimentResult run_replay(AllocatorStrategy& allocator, const Trace& trace,
                            const ExperimentConfig& config, BuildProvenance provenance);

/// Run a trace concurrently. The trace is partitioned by its worker field; each
/// worker stream runs in its own thread. A strategy that is not thread-safe is refused
/// for more than one thread. Operations on one allocation keep their order, also when
/// different workers perform them; a barrier and a reset separate everything before them
/// from everything after them.
ExperimentResult run_concurrent(AllocatorStrategy& allocator, const Trace& trace,
                                const ExperimentConfig& config, std::uint32_t threads,
                                BuildProvenance provenance);

} // namespace allocator_lab
