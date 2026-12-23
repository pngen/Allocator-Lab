// Allocator Lab 1.0.0
// Regression tests, one for each group of corrected defects.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "allocator_lab/allocators.hpp"
#include "allocator_lab/events.hpp"
#include "allocator_lab/experiment.hpp"
#include "allocator_lab/report.hpp"
#include "allocator_lab/workload.hpp"
#include "tests/test_framework.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <thread>

using namespace allocator_lab;
namespace fs = std::filesystem;

namespace {

AllocationRequest bytes(std::size_t size, std::size_t alignment = 0) {
    AllocationRequest r; r.size = size; r.alignment = alignment;
    return r;
}

// A folder of this process alone, and the current folder while it exists.
class Folder {
public:
    Folder() : before_(fs::current_path()), path_(fs::temp_directory_path() / ("allocator_lab_test_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()))) {
        fs::create_directories(path_);
        fs::current_path(path_);
    }
    ~Folder() { std::error_code ec; fs::current_path(before_, ec); fs::remove_all(path_, ec); }
    const fs::path& path() const { return path_; }
private:
    fs::path before_, path_;
};

TraceEntry entry(TraceOperationType op, AllocationId id, std::uint64_t size = 64, WorkerId worker = 0) {
    TraceEntry e; e.op = op; e.id = id; e.size = size; e.worker = worker;
    return e;
}
Trace trace_of(std::vector<TraceEntry> entries) {
    Trace t; t.entries = std::move(entries);
    for (std::size_t i = 0; i < t.entries.size(); ++i) t.entries[i].seq = t.entries[i].step = i;
    return t;
}
constexpr auto kAlloc = TraceOperationType::Allocate;
constexpr auto kFree = TraceOperationType::Free;

// The exit code of the command line program; its output is in out.txt and err.txt.
int cli(const std::string& arguments) {
    const std::string command = "\"\"" + std::string(ALLOCATOR_LAB_TEST_CLI) + "\" " + arguments + " > out.txt 2> err.txt\"";
    return std::system(command.c_str());
}
std::string text_of(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

} // namespace

TEST(regression_another_domain_is_refused) {
    SystemAllocator system;
    AllocationRequest r = bytes(64); r.domain = MemoryDomain::Device;
    REQUIRE(system.allocate(r).error.code == ErrorCode::not_supported);
    REQUIRE_EQ(system.statistics().failure_count, 1u);
}

TEST(regression_freed_memory_is_poisoned) {
    FixedPool pool(64, 8);
    AllocationRequest r = bytes(64); r.flags = AllocationFlags::PoisonFree;
    AllocationResult a = pool.allocate(r);
    std::memset(a.address, 1, 64);
    REQUIRE(pool.free(a.id).ok());   // the block still belongs to the pool
    REQUIRE_EQ(static_cast<int>(static_cast<unsigned char*>(a.address)[63]), 0xCD);
}

TEST(regression_reallocate_checks_the_alignment) {
    SystemAllocator system;
    AllocationResult a = system.allocate(bytes(64));
    REQUIRE(system.reallocate(a.id, bytes(128, 4096)).error.code == ErrorCode::alignment_unsupported);
    REQUIRE(system.free(a.id).ok());
}

TEST(regression_impossible_configurations_are_refused) {
    REQUIRE(!SlabAllocator(SIZE_MAX - 7, 4096).allocate(bytes(16)).error.ok());
    REQUIRE(!FixedPool(SIZE_MAX / 8 + 2, 8).allocate(bytes(16)).error.ok());
    REQUIRE(!BuddyAllocator(3).allocate(bytes(1)).error.ok());
    REQUIRE(!BuddyAllocator(70).allocate(bytes(16)).error.ok());
}

TEST(regression_superblock_sizes_need_not_be_powers_of_two) {
    for (std::size_t superblock : { std::size_t{1}, std::size_t{100}, std::size_t{5000}, std::size_t{100001} }) {
        FreeListAllocator list(superblock);
        SegregatedAllocator bins(superblock);
        for (AllocatorStrategy* a : { static_cast<AllocatorStrategy*>(&list), static_cast<AllocatorStrategy*>(&bins) }) {
            std::vector<AllocationResult> live;
            for (int i = 1; i <= 60; ++i) {
                live.push_back(a->allocate(bytes(static_cast<std::size_t>(i) * 37)));
                REQUIRE(live.back().error.ok());
                std::memset(live.back().address, i, live.back().size);
            }
            for (int i = 1; i <= 60; ++i) {
                const auto& r = live[static_cast<std::size_t>(i - 1)];
                REQUIRE_EQ(static_cast<int>(static_cast<unsigned char*>(r.address)[r.size - 1]), i);
                REQUIRE(a->free(r.id).ok());
            }
            a->shutdown();
        }
    }
}

TEST(regression_a_superblock_may_be_as_large_as_the_limit) {
    FreeListAllocator list(SIZE_MAX, 1u << 20);
    SegregatedAllocator bins(SIZE_MAX, 1u << 20);
    for (AllocatorStrategy* a : { static_cast<AllocatorStrategy*>(&list), static_cast<AllocatorStrategy*>(&bins) }) {
        REQUIRE(a->allocate(bytes(64)).error.ok());
        REQUIRE_EQ(a->statistics().live.reserved, 1u << 20);
    }
}

TEST(regression_a_query_names_the_domain_that_was_asked_for) {
    AlignedAllocator aligned;
    AllocationRequest r = bytes(64, 256); r.domain = MemoryDomain::Aligned;
    AllocationInfo info;
    REQUIRE(aligned.query(aligned.allocate(r).id, info).ok());
    REQUIRE(info.domain == MemoryDomain::Aligned);
}

TEST(regression_size_classes_are_used_in_order_and_to_the_limit) {
    SizeClassPool unsorted({ 4096, 64 });
    REQUIRE_EQ(unsorted.allocate(bytes(64)).size, 64u);
    SizeClassPool little({ 1024 }, 2048);
    REQUIRE(little.allocate(bytes(1024)).error.ok());
    REQUIRE(little.allocate(bytes(1024)).error.ok());
    REQUIRE(!little.allocate(bytes(1024)).error.ok());
    unsorted.shutdown(); little.shutdown();
}

TEST(regression_trim_returns_what_nothing_uses) {
    FixedPool pool(64, 64);
    FreeListAllocator list;
    SizeClassPool classes;
    for (AllocatorStrategy* a : { static_cast<AllocatorStrategy*>(&pool), static_cast<AllocatorStrategy*>(&list), static_cast<AllocatorStrategy*>(&classes) }) {
        AllocationResult r = a->allocate(bytes(48));
        REQUIRE(a->free(r.id).ok());
        REQUIRE(a->trim().ok());
        REQUIRE_EQ(a->statistics().live.reserved, 0u);
    }
}

TEST(regression_fresh_memory_is_not_reported_as_reused) {
    ArenaAllocator arena; FreeListAllocator list; BuddyAllocator buddy(20); SegregatedAllocator bins;
    REQUIRE(!arena.allocate(bytes(64)).reused_backing);
    for (AllocatorStrategy* a : { static_cast<AllocatorStrategy*>(&list), static_cast<AllocatorStrategy*>(&buddy), static_cast<AllocatorStrategy*>(&bins) }) {
        AllocationResult little = a->allocate(bytes(16)), wall = a->allocate(bytes(16));
        REQUIRE(a->free(little.id).ok());
        AllocationResult large = a->allocate(bytes(4096));   // does not fit where `little` was
        REQUIRE(!large.reused_backing);
        REQUIRE(a->allocate(bytes(16)).reused_backing);
        REQUIRE(a->statistics().fragmentation.internal_fragmentation < 0.9);   // waste in blocks, not free backing
        REQUIRE(wall.error.ok());
        a->shutdown();
    }
    arena.shutdown();
}

#if defined(_WIN32)
TEST(regression_a_shared_name_has_one_creator) {
    const std::string name = "allocator_lab_test_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    SharedAllocator first(name, 65536, SharedAllocator::Mode::Create);
    AllocationResult a = first.allocate(bytes(64));
    REQUIRE(first.publish(a.id).ok());
    SharedAllocator second(name, 65536, SharedAllocator::Mode::Create);
    REQUIRE(!second.initialized());
    REQUIRE(first.published_offset() != 0);
}

TEST(regression_a_closed_region_refuses) {
    Folder folder;
    SharedAllocator shared("allocator_lab_test_closed_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()), 65536, SharedAllocator::Mode::Create);
    MappedAllocator mapped("closed.map", 65536, true);
    for (AllocatorStrategy* a : { static_cast<AllocatorStrategy*>(&shared), static_cast<AllocatorStrategy*>(&mapped) }) {
        REQUIRE(a->allocate(bytes(64)).error.ok());
        a->shutdown();
        REQUIRE(!a->allocate(bytes(64)).error.ok());
        REQUIRE_EQ(a->statistics().live.live_count, 0u);
    }
}

TEST(regression_two_files_are_two_mappings) {
    Folder folder;
    fs::create_directories("one"); fs::create_directories("two");
    fs::current_path(folder.path() / "one");
    MappedAllocator first("same.map", 65536, true);
    fs::current_path(folder.path() / "two");
    MappedAllocator second("same.map", 65536, true);
    fs::current_path(folder.path());
    AllocationResult a = first.allocate(bytes(64)), b = second.allocate(bytes(64));
    REQUIRE(a.error.ok()); REQUIRE(b.error.ok());
    std::memset(a.address, 1, 64); std::memset(b.address, 2, 64);
    first.shutdown(); second.shutdown();
    // Each file holds its own block and nothing of the other one.
    const auto holds = [](const char* file, char value) {
        std::ifstream in(file, std::ios::binary);
        const std::string all(std::istreambuf_iterator<char>(in), {});
        return all.find(std::string(64, value)) != std::string::npos;
    };
    REQUIRE(holds("one/same.map", 1)); REQUIRE(!holds("one/same.map", 2));
    REQUIRE(holds("two/same.map", 2)); REQUIRE(!holds("two/same.map", 1));
}

TEST(regression_a_foreign_file_stays_as_it_is) {
    Folder folder;
    { std::ofstream f("notes.txt", std::ios::binary); f << std::string(5000, 'x'); }
    MappedAllocator opened("notes.txt", 1u << 20, false);
    REQUIRE(!opened.initialized());
    REQUIRE_EQ(fs::file_size("notes.txt"), 5000u);
}
#endif

TEST(regression_a_registry_refuses_nothing) {
    AllocatorRegistry registry;
    REQUIRE_EQ(registry.register_allocator(nullptr), 0u);
    REQUIRE(!registry.register_allocator_at(nullptr, 5).ok());
}

TEST(regression_a_sink_receives_the_message) {
    EventLog log;
    std::string seen;
    log.set_sink([&](const Event& e) { seen = e.message; });
    log.emit(EventType::ReportWritten, 0, 0, "a message that is longer than any little string buffer");
    REQUIRE_EQ(seen, "a message that is longer than any little string buffer");
}

TEST(regression_an_estimate_stays_below_the_maximum) {
    LatencyCollector c(0);
    for (int i = 0; i < 100; ++i) c.add(1000);
    REQUIRE_EQ(c.summary().p99, 1000.0);
}

TEST(regression_throughput_counts_what_succeeded) {
    FixedPool pool(64, 1);
    const Trace t = trace_of({ entry(kAlloc, 1), entry(kAlloc, 2), entry(kAlloc, 3), entry(kFree, 1) });
    ExperimentResult r = run_replay(pool, t, ExperimentConfig{}, BuildProvenance{});
    REQUIRE_EQ(r.success_count, 2u);
    REQUIRE_EQ(r.throughput.operations, 2u);
    REQUIRE_EQ(r.throughput.allocations, 1u);
    ExperimentConfig warm; warm.warmup_ops = 4;
    REQUIRE_EQ(run_replay(pool, t, warm, BuildProvenance{}).throughput.operations, 0u);
}

TEST(regression_a_trace_is_repeated) {
    SystemAllocator system;
    ExperimentConfig c; c.iterations = 3;
    ExperimentResult r = run_replay(system, trace_of({ entry(kAlloc, 1), entry(kAlloc, 2), entry(kFree, 1) }), c, BuildProvenance{});
    REQUIRE_EQ(r.success_count, 9u);
    REQUIRE_EQ(system.statistics().live.live_count, 1u);
    system.shutdown();
}

TEST(regression_nothing_survives_a_reset) {
    const Trace t = trace_of({ entry(kAlloc, 1), entry(TraceOperationType::Reset, 0), entry(kAlloc, 1), entry(kFree, 1) });
    REQUIRE(validate_trace(t).ok());
    REQUIRE(!validate_trace(trace_of({ entry(kAlloc, 1), entry(TraceOperationType::Reset, 9), entry(kFree, 1) })).ok());
    FreeListAllocator list;
    ExperimentResult r = run_replay(list, t, ExperimentConfig{}, BuildProvenance{});
    REQUIRE_EQ(r.success_count, 4u);
    REQUIRE_EQ(r.failure_count, 0u);
}

TEST(regression_another_worker_may_free) {
    std::vector<TraceEntry> entries;
    for (AllocationId id = 1; id <= 2000; ++id) { entries.push_back(entry(kAlloc, id, 64, 0)); entries.push_back(entry(kFree, id, 64, 1)); }
    SystemAllocator system;
    ExperimentResult r = run_concurrent(system, trace_of(std::move(entries)), ExperimentConfig{}, 2, BuildProvenance{});
    REQUIRE_EQ(r.failure_count, 0u);
    REQUIRE_EQ(system.statistics().live.live_count, 0u);
}

TEST(regression_a_barrier_and_a_warm_up_order_the_workers) {
    std::vector<TraceEntry> entries;
    AllocationId id = 0;
    for (int round = 0; round < 20; ++round) {
        for (WorkerId w = 0; w < 4; ++w) entries.push_back(entry(kAlloc, ++id, 64, w));
        entries.push_back(entry(TraceOperationType::Reset, 0, 0, static_cast<WorkerId>(round % 4)));
        entries.push_back(entry(TraceOperationType::Barrier, 0, 0, 1));
    }
    FreeListAllocator list;
    ExperimentConfig c; c.warmup_ops = 10; c.snapshot_interval = 10;
    ExperimentResult r = run_concurrent(list, trace_of(std::move(entries)), c, 4, BuildProvenance{});
    REQUIRE_EQ(r.failure_count, 0u);
    REQUIRE_EQ(list.statistics().live.live_count, 0u);
    REQUIRE_EQ(r.snapshots.size(), 11u);
}

namespace {
class OneThread : public SystemAllocator {
public:
    OneThread() { caps_ = SystemAllocator::capabilities(); caps_.is_thread_safe = false; caps_.is_single_thread_only = true; }
    const AllocatorCapabilities& capabilities() const noexcept override { return caps_; }
private:
    AllocatorCapabilities caps_;
};
} // namespace

TEST(regression_a_single_thread_strategy_is_not_shared) {
    OneThread one;
    const Trace t = trace_of({ entry(kAlloc, 1, 64, 0), entry(kAlloc, 2, 64, 1) });
    REQUIRE_EQ(run_concurrent(one, t, ExperimentConfig{}, 2, BuildProvenance{}).success_count, 0u);
    REQUIRE_EQ(run_concurrent(one, t, ExperimentConfig{}, 1, BuildProvenance{}).success_count, 2u);
    one.shutdown();
}

namespace {
// Damages the first block it handed out whenever it hands out another one.
class Careless : public SystemAllocator {
public:
    AllocationResult allocate(const AllocationRequest& r) override {
        AllocationResult a = SystemAllocator::allocate(r);
        if (first_) first_[0] ^= 0xFF;
        else first_ = static_cast<unsigned char*>(a.address);
        return a;
    }
private:
    unsigned char* first_ = nullptr;
};
} // namespace

TEST(regression_a_damaged_payload_is_found_without_a_free) {
    ExperimentConfig c; c.verify_payload = true;
    const auto damaged = [&](std::vector<TraceEntry> entries) {
        Careless careless;
        const ExperimentResult r = run_replay(careless, trace_of(std::move(entries)), c, BuildProvenance{});
        REQUIRE_EQ(r.failure_count, r.payload_errors);
        return r.payload_errors;
    };
    REQUIRE_EQ(damaged({ entry(kAlloc, 1), entry(kAlloc, 2), entry(kFree, 1) }), 1u);
    REQUIRE_EQ(damaged({ entry(kAlloc, 1), entry(kAlloc, 2) }), 1u);
    REQUIRE_EQ(damaged({ entry(kAlloc, 1), entry(kAlloc, 2), entry(TraceOperationType::Reset, 0) }), 1u);
}

TEST(regression_a_payload_is_damaged_once) {
    // Both checks of the reallocation see the same damage.
    Careless careless;
    ExperimentConfig c; c.verify_payload = true;
    const Trace t = trace_of({ entry(kAlloc, 1), entry(kAlloc, 2), entry(TraceOperationType::Reallocate, 1, 128), entry(kFree, 1), entry(kFree, 2) });
    REQUIRE_EQ(run_replay(careless, t, c, BuildProvenance{}).payload_errors, 1u);
}

TEST(regression_a_capture_holds_only_its_own_outcomes) {
    Trace first, second;
    ExperimentConfig c;
    SystemAllocator system;
    c.capture = &first;
    (void)run_replay(system, trace_of({ entry(kAlloc, 1), entry(kFree, 1) }), c, BuildProvenance{});
    REQUIRE(first.entries[1].has_status);
    ArenaAllocator arena;   // frees nothing: the free is skipped
    c.capture = &second;
    REQUIRE_EQ(run_replay(arena, first, c, BuildProvenance{}).skipped_count, 1u);
    REQUIRE(second.entries[0].has_status);
    REQUIRE(!second.entries[1].has_status);
}

namespace {
class Throwing : public SystemAllocator {
public:
    AllocationResult allocate(const AllocationRequest&) override { throw std::runtime_error("no answer"); }
};
} // namespace

TEST(regression_a_capture_holds_the_failure_of_a_strategy_that_throws) {
    Throwing throwing;
    Trace captured;
    ExperimentConfig c; c.capture = &captured;
    REQUIRE_EQ(run_replay(throwing, trace_of({ entry(kAlloc, 1), entry(kFree, 1) }), c, BuildProvenance{}).failure_count, 1u);
    REQUIRE(captured.entries[0].has_status && !captured.entries[0].status_success);
    REQUIRE_EQ(captured.entries[0].error_code, static_cast<std::uint16_t>(ErrorCode::operation_failed));
    REQUIRE(!captured.entries[1].has_status);   // nothing to free: skipped
}

TEST(regression_a_snapshot_counts_the_operations_of_all_passes) {
    SystemAllocator system;
    ExperimentConfig c; c.iterations = 2; c.snapshot_interval = 1;
    const ExperimentResult r = run_replay(system, trace_of({ entry(kAlloc, 1), entry(kFree, 1) }), c, BuildProvenance{});
    REQUIRE_EQ(r.snapshots.size(), 4u);
    REQUIRE_EQ(r.snapshots.back().step, 4u);
}

TEST(regression_a_trace_value_is_read_as_a_whole) {
    std::vector<std::uint8_t> b = trace_to_binary(trace_of({ entry(kAlloc, 1) }));
    b[b.size() - 68 + 18] = 1;   // the operation 0 becomes 65536
    Trace out = trace_of({ entry(kAlloc, 7) });
    REQUIRE(!trace_from_binary(b, out).ok());
    REQUIRE_EQ(out.entry_count(), 1u);
    REQUIRE_EQ(out.entries[0].id, 7u);
}

TEST(regression_what_is_written_can_be_read) {
    Folder folder;
    Trace t = trace_of({ entry(kAlloc, 1), entry(TraceOperationType::Trim, 0), entry(kFree, 1) });
    t.name = "bell\x07 and \xC3\xA4";
    Trace out;
    REQUIRE(trace_from_json(trace_to_json(t), out).ok());
    REQUIRE_EQ(out.name, t.name);
    REQUIRE(save_trace_json(t, "t.json").ok());
    REQUIRE(!save_trace_json(trace_of({ entry(kFree, 5) }), "t.json").ok());   // could not be loaded again
    REQUIRE(load_trace_json("t.json", out).ok());
    REQUIRE_EQ(out.entry_count(), 3u);
}

TEST(regression_a_trace_with_an_unknown_error_code_is_not_saved) {
    Folder folder;
    Trace t = trace_of({ entry(kAlloc, 1) });
    t.entries[0].has_status = true; t.entries[0].error_code = 999;
    REQUIRE(!save_trace_json(t, "t.json").ok());
    REQUIRE(!save_trace_binary(t, "t.bin").ok());
}

TEST(regression_a_workload_does_what_it_is_told) {
    WorkloadConfig c;
    c.operations = 200; c.live_target = 20; c.realloc_fraction = 0.0; c.max_size = 4096;
    c.size_dist = SizeDistribution::CallerSequence; c.size_sequence = { 100, 200, 300 };
    c.free_order = FreeOrder::Fifo;
    Trace t;
    REQUIRE(generate_workload(c, t).ok());
    std::size_t allocations = 0;
    AllocationId freed = 0;
    for (const TraceEntry& e : t.entries) {
        if (e.op == kAlloc) REQUIRE_EQ(e.size, c.size_sequence[allocations++ % 3]);
        if (e.op == kFree) { REQUIRE_EQ(e.id, freed + 1); freed = e.id; }
    }
    WorkloadConfig wrong; wrong.min_size = 100; wrong.max_size = 10;
    REQUIRE(!generate_workload(wrong, t).ok());
    WorkloadConfig bursts, steady; bursts.operations = steady.operations = 5000; bursts.live_target = steady.live_target = 100; bursts.burstiness = 1.0;
    const auto peak = [](const WorkloadConfig& w) {
        Trace x; REQUIRE(generate_workload(w, x).ok());
        std::size_t live = 0, most = 0;
        for (const TraceEntry& e : x.entries) { live += e.op == kAlloc; live -= e.op == kFree; most = (std::max)(most, live); }
        return most;
    };
    REQUIRE(peak(bursts) > peak(steady) + 5);
}

TEST(regression_weights_compare_like_with_like) {
    ComparisonReport report;
    ComparisonEntry a, b;
    a.name = "a \"quoted\""; a.ops_per_sec = 1000000; a.alloc_p99 = 100;
    b.name = "b"; b.ops_per_sec = 900000; b.alloc_p99 = 50;
    report.entries = { a, b };
    report.weights = { { "throughput", 1.0 }, { "p99", 1.0 } };
    apply_weighted_score(report);
    REQUIRE(report.entries[1].weighted_score > report.entries[0].weighted_score);
    REQUIRE(report.entries[1].has_weighted_score);
    const std::string json = report_to_json(report);
    REQUIRE(json.find("a \\\"quoted\\\"") != std::string::npos);
    REQUIRE(json.find("\"score\"") != std::string::npos);
}

TEST(regression_what_was_not_observed_is_no_result) {
    // `system` sees neither its free spans nor its backing; the free list has holes.
    std::vector<TraceEntry> entries;
    for (AllocationId id = 1; id <= 64; ++id) entries.push_back(entry(kAlloc, id, 4096));
    for (AllocationId id = 1; id <= 64; id += 2) entries.push_back(entry(kFree, id));
    const Trace t = trace_of(std::move(entries));
    SystemAllocator system; FreeListAllocator list;
    const std::vector<ExperimentResult> results = { run_replay(system, t, ExperimentConfig{}, BuildProvenance{}), run_replay(list, t, ExperimentConfig{}, BuildProvenance{}) };
    ComparisonReport report = build_comparison(results);
    report.weights = { { "fragmentation", 1.0 } };
    apply_weighted_score(report);
    REQUIRE(report.entries[1].external_fragmentation > 0.0);
    REQUIRE(report.entries[1].weighted_score > report.entries[0].weighted_score);
    const std::string json = report_to_json(report), one = result_to_json(results[0]);
    REQUIRE(json.find("\"external_fragmentation\": \"unsupported\"") != std::string::npos);
    REQUIRE(json.find("\"external_fragmentation\": 0") != std::string::npos);
    REQUIRE(one.find("\"external_frag\": \"unsupported\"") != std::string::npos);
    REQUIRE(report_to_text(report).find("unsupported") != std::string::npos);
    REQUIRE(report_to_csv(report).find("unsupported") != std::string::npos);
    REQUIRE(result_to_text(results[0]).find("external_frag=unsupported") != std::string::npos);
    REQUIRE(result_to_csv_row(results[0]).find("unsupported") != std::string::npos);
    REQUIRE(result_to_csv_row(results[1]).find("unsupported") == std::string::npos);
}

#if defined(_WIN32)
TEST(regression_the_command_line_answers_for_itself) {
    Folder folder;
    const std::string little = " --ops 300 --max-size 4096";
    REQUIRE_EQ(cli("run --json" + little), 0);
    REQUIRE_EQ(text_of("out.txt").substr(0, 1), "{");
    REQUIRE_EQ(cli("concurrency --allocator nothing" + little), 2);
    REQUIRE_EQ(cli("compare --allocators system,nothing" + little), 2);
    REQUIRE_EQ(cli("compare --allocators system --weights throughput=fast" + little), 2);
    REQUIRE_EQ(cli("run --ops 18446744073709551617"), 2);
    REQUIRE(cli("run --output no/such/folder/x.txt" + little) != 0);
    REQUIRE_EQ(cli("run --allocator mapped" + little), 0);
    REQUIRE(!fs::exists("allocator_lab_cli.map"));
    REQUIRE_EQ(cli("trace-generate --trace t.json" + little), 0);
    REQUIRE_EQ(cli("trace-capture --trace t.json --output captured.json"), 0);
    Trace t;
    REQUIRE(load_trace_json("captured.json", t).ok());
    REQUIRE(t.entries[0].has_status);
    for (const char* command : { "shared", "mmap", "benchmark" }) {
        REQUIRE_EQ(cli(command + little), 0);
        REQUIRE(text_of("out.txt").size() > 200);
    }
}
#endif
