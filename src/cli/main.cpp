// Allocator Lab 1.0.0
// Command-line interface.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "allocator_lab/allocators.hpp"
#include "allocator_lab/allocator_registry.hpp"
#include "allocator_lab/backend.hpp"
#include "allocator_lab/experiment.hpp"
#include "allocator_lab/provenance.hpp"
#include "allocator_lab/report.hpp"
#include "allocator_lab/workload.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace allocator_lab;

namespace {

const char* kVersion = "1.0.0";

struct Cli {
    std::string command;
    std::map<std::string, std::string> opts;
};

Cli parse_args(const std::vector<std::string>& tokens, std::string& err) {
    Cli cli;
    bool have_cmd = false;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const std::string& t = tokens[i];
        if (t == "--json") {   // a switch; a value of 1 or true is accepted as before
            cli.opts["json"] = "1";
            if (i + 1 < tokens.size() && (tokens[i + 1] == "1" || tokens[i + 1] == "true")) ++i;
            continue;
        }
        if (t.size() >= 2 && t[0] == '-' && t[1] == '-') {
            if (i + 1 >= tokens.size()) { err = "option " + t + " requires a value"; return cli; }
            cli.opts[t.substr(2)] = tokens[++i];
        } else if (t.size() >= 1 && t[0] == '-') {
            if (i + 1 >= tokens.size()) { err = "option " + t + " requires a value"; return cli; }
            cli.opts[t.substr(1)] = tokens[++i];
        } else {
            if (!have_cmd) { cli.command = t; have_cmd = true; }
            else { err = "unexpected positional argument: " + t; return cli; }
        }
    }
    for (const auto& kv : cli.opts) {
        static const char* known[] = { "json", "output", "ops", "live", "live-bytes", "min-size", "max-size", "seed", "distribution", "alignment", "domain", "allocator", "allocators", "weights", "trace" };
        bool found = false;
        for (const char* k : known) found |= kv.first == k;
        if (!found) { err = "unknown option: " + kv.first; return cli; }
    }
    return cli;
}

bool get_u64(const Cli& cli, const std::string& key, std::uint64_t def, std::uint64_t& out, std::string& err) {
    auto it = cli.opts.find(key);
    if (it == cli.opts.end()) { out = def; return true; }
    const std::string& s = it->second;
    if (s.empty()) { err = "empty value for --" + key; return false; }
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < s.size(); ++i) { char c = s[i]; if (c != '0' && c != '1' && c != '2' && c != '3' && c != '4' && c != '5' && c != '6' && c != '7' && c != '8' && c != '9') { err = "non-numeric --" + key + " (" + s + ")"; return false; } const std::uint64_t digit = static_cast<std::uint64_t>(c - '0'); if (v > (UINT64_MAX - digit) / 10) { err = "--" + key + " is too large"; return false; } v = v * 10 + digit; }
    out = v; return true;
}

bool get_size(const Cli& cli, const std::string& key, std::size_t def, std::size_t& out, std::string& err) {
    std::uint64_t u = 0;
    if (!get_u64(cli, key, static_cast<std::uint64_t>(def), u, err)) return false;
    out = static_cast<std::size_t>(u); return true;
}

// Names and files of this run alone: nothing of another run or of the user is touched.
std::string run_name() {
    static const std::string name = "allocator_lab_cli_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    static std::atomic<int> n{0};
    return name + "_" + std::to_string(++n);
}
struct TemporaryFiles {
    std::vector<std::filesystem::path> paths;
    ~TemporaryFiles() { std::error_code ec; for (const auto& p : paths) std::filesystem::remove(p, ec); }
} temporary_files;
std::string temporary_file() {
    temporary_files.paths.push_back(std::filesystem::temp_directory_path() / (run_name() + ".map"));
    const std::u8string s = temporary_files.paths.back().u8string();
    return std::string(s.begin(), s.end());
}

std::unique_ptr<AllocatorStrategy> make_allocator(const std::string& name) {
    if (name == "system") return std::make_unique<SystemAllocator>();
    if (name == "aligned") return std::make_unique<AlignedAllocator>();
    if (name == "fixed_pool") return std::make_unique<FixedPool>(64, 1u << 20);
    if (name == "size_class_pool") return std::make_unique<SizeClassPool>();
    if (name == "slab") return std::make_unique<SlabAllocator>(256);
    if (name == "arena") return std::make_unique<ArenaAllocator>();
    if (name == "free_list") return std::make_unique<FreeListAllocator>();
    if (name == "buddy") return std::make_unique<BuddyAllocator>(24);
    if (name == "segregated_fit") return std::make_unique<SegregatedAllocator>();
    if (name == "pinned") return std::make_unique<PinnedAllocator>();
    if (name == "cuda") return std::make_unique<CudaDirectAllocator>();
    if (name == "cuda_pool") return std::make_unique<CudaPoolAllocator>();
    if (name == "shared") return std::make_unique<SharedAllocator>(run_name(), 8ull << 20, SharedAllocator::Mode::Create);
    if (name == "mapped") return std::make_unique<MappedAllocator>(temporary_file(), 8ull << 20, true);
    return nullptr;
}

WorkloadConfig workload_from_opts(const Cli& cli, bool& ok, std::string& err) {
    WorkloadConfig c;
    std::size_t v;
    ok = get_size(cli, "ops", 100000, v, err); if (!ok) return c; c.operations = v;
    ok = get_size(cli, "live", 0, v, err); if (!ok) return c; c.live_target = v;
    ok = get_size(cli, "live-bytes", 0, v, err); if (!ok) return c; c.working_set_target = v;
    ok = get_size(cli, "min-size", 16, v, err); if (!ok) return c; c.min_size = v;
    ok = get_size(cli, "max-size", 8 * 1024 * 1024, v, err); if (!ok) return c; c.max_size = v;
    std::uint64_t u;
    ok = get_u64(cli, "seed", c.seed, u, err); if (!ok) return c; c.seed = u;
    std::string d = cli.opts.count("distribution") ? cli.opts.at("distribution") : "log_uniform";
    if (d == "fixed") c.size_dist = SizeDistribution::Fixed;
    else if (d == "uniform") c.size_dist = SizeDistribution::Uniform;
    else if (d == "log_uniform") c.size_dist = SizeDistribution::LogUniform;
    else if (d == "geometric") c.size_dist = SizeDistribution::Geometric;
    else if (d == "bimodal") c.size_dist = SizeDistribution::Bimodal;
    else if (d == "multimodal") c.size_dist = SizeDistribution::MultiModal;
    else if (d == "power_law") c.size_dist = SizeDistribution::PowerLaw;
    else { err = "unknown distribution: " + d; ok = false; return c; }
    if (cli.opts.count("alignment")) { c.alignment_dist = AlignmentDistribution::Fixed; std::size_t a; ok = get_size(cli, "alignment", 64, a, err); if (!ok) return c; c.alignments.push_back(a); }
    std::string dom = cli.opts.count("domain") ? cli.opts.at("domain") : "host";
    if (dom == "host") c.domain = MemoryDomain::Host;
    else if (dom == "aligned") c.domain = MemoryDomain::Aligned;
    else if (dom == "pinned") c.domain = MemoryDomain::Pinned;
    else if (dom == "device") c.domain = MemoryDomain::Device;
    else if (dom == "shared") c.domain = MemoryDomain::Shared;
    else if (dom == "mapped") c.domain = MemoryDomain::Mapped;
    else { err = "unknown domain: " + dom; ok = false; return c; }
    return c;
}

// 0 when the run came to its end and no payload was damaged. Refused operations are
// results, not errors of the program.
int verdict(const ExperimentResult& res) {
    if (!res.error.ok()) { std::cerr << "error: " << res.allocator_name << ": " << res.error.message << "\n"; return 1; }
    if (res.payload_errors != 0) { std::cerr << "error: " << res.allocator_name << ": " << res.payload_errors << " payloads were damaged\n"; return 1; }
    return 0;
}

int write_output(const std::string& output, const std::string& text) {
    if (output.empty()) return 0;
    Error e = write_text_file(output, text);
    if (e) { std::cerr << "error: " << e.message << "\n"; return 1; }
    return 0;
}

bool parse_weights(const std::string& s, std::vector<WeightDimension>& out) {
    for (std::size_t at = 0; at <= s.size();) {
        const std::size_t end = std::min(s.find(',', at), s.size()), eq = s.find('=', at);
        double w = 0.0;
        if (eq == std::string::npos || eq >= end) return false;
        const auto r = std::from_chars(s.data() + eq + 1, s.data() + end, w);
        if (r.ec != std::errc() || r.ptr != s.data() + end) return false;
        out.push_back({ s.substr(at, eq - at), w });
        at = end + 1;
    }
    return true;
}

int run_single(const std::string& aname, const WorkloadConfig& wc, bool json, const std::string& output) {
    auto alloc = make_allocator(aname);
    if (!alloc) { std::cerr << "error: unknown allocator: " << aname << "\n"; return 2; }
    Trace trace;
    Error ge = generate_workload(wc, trace);
    if (ge) { std::cerr << "error: workload generation: " << ge.message << "\n"; return 1; }
    ExperimentConfig ec; ec.verify_payload = true;
    ExperimentResult res = run_replay(*alloc, trace, ec, make_provenance(ALLOCATOR_LAB_BUILD_CONFIG));
    std::string out = json ? result_to_json(res) : result_to_text(res);
    std::cout << out;
    const int written = write_output(output, out);
    return verdict(res) != 0 ? 1 : written;
}

std::string usage() {
    return "Usage: allocator-lab <command> [options]\n"
           "Commands: info, allocators, capabilities, run, compare, trace-generate, trace-capture, trace-replay, inspect-trace, stress, fragmentation, concurrency, cuda, pinned, shared, mmap, report, explain, benchmark\n";
}

} // namespace

static int run(int argc, char** argv) {
    std::vector<std::string> tokens(argv + 1, argv + argc);
    std::string err;
    Cli cli = parse_args(tokens, err);
    if (!err.empty() || cli.command.empty()) { std::cerr << "error: " << (err.empty() ? "no command" : err) << "\n" << usage(); return 2; }
    bool json = cli.opts.count("json") != 0;
    std::string output = cli.opts.count("output") ? cli.opts.at("output") : std::string();

    if (cli.command == "info") {
        BuildProvenance p = make_provenance(ALLOCATOR_LAB_BUILD_CONFIG);
        std::cout << "Allocator Lab " << kVersion << "\n";
        std::cout << "OS: " << p.os << "\nArch: " << p.architecture << "\nCPU: " << p.cpu_model << "\n";
        std::cout << "Logical cores: " << p.logical_cores << "\nPhysical cores: " << p.physical_cores << "\n";
        std::cout << "RAM: " << (p.system_ram_bytes / (1024ull * 1024ull)) << " MiB\n";
        std::cout << "Compiler: " << p.compiler << " " << p.compiler_version << "\n";
        std::cout << "CMake: " << p.cmake_version << "\nGit: " << p.git_revision << "\nConfig: " << p.build_config << "\n";
        DeviceInfo di = query_device_info("cuda");
        if (di.available) std::cout << "CUDA device: " << di.name << " | " << (di.total_memory_bytes / (1024u*1024u)) << " MiB | driver " << di.driver_version << " | runtime " << di.runtime_version << "\n";
        else std::cout << "CUDA: " << (di.has_cuda_build ? "built but no device" : "not built") << "\n";
        return 0;
    }

    if (cli.command == "allocators" || cli.command == "capabilities") {
        AllocatorRegistry r; register_builtin_allocators(r);
        r.for_each([&](AllocatorStrategy& a) {
            const AllocatorCapabilities& c = a.capabilities();
            std::cout << a.id() << "  " << a.name() << " (" << allocator_kind_name(a.kind()) << ")\n";
            std::cout << "    allocate=" << c.supports_allocate << " free=" << c.supports_free << " realloc=" << c.supports_reallocate
                      << " trim=" << c.supports_trim << " reset=" << c.supports_reset << " thread_safe=" << c.is_thread_safe
                      << " per_obj_free=" << c.allows_per_object_free << " aligned=" << c.supports_alignment << "\n";
            if (!c.notes.empty()) std::cout << "    notes: " << c.notes << "\n";
        });
        return 0;
    }

    if (cli.command == "run" || cli.command == "report" || cli.command == "fragmentation" || cli.command == "stress" || cli.command == "shared" || cli.command == "mmap") {
        bool ok; std::string we;
        WorkloadConfig wc = workload_from_opts(cli, ok, we);
        if (!ok) { std::cerr << "error: " << we << "\n"; return 2; }
        // What the command stands for, unless the options say otherwise.
        const auto preset = [&](std::uint64_t live, std::uint64_t ops, std::size_t max_size) {
            if (!cli.opts.count("live")) wc.live_target = live;
            if (!cli.opts.count("ops")) wc.operations = ops;
            if (!cli.opts.count("max-size")) wc.max_size = std::max(max_size, wc.min_size);
        };
        if (cli.command == "fragmentation") preset(4096, 200000, 65536);
        if (cli.command == "stress") preset(8192, 500000, 65536);
        std::string aname = cli.opts.count("allocator") ? cli.opts.at("allocator") : "system";
        if (cli.command == "shared" || cli.command == "mmap") { preset(256, 1000, 4096); aname = cli.command == "shared" ? "shared" : "mapped"; }
        return run_single(aname, wc, json, output);
    }

    if (cli.command == "compare" || cli.command == "benchmark") {
        bool ok; std::string we;
        WorkloadConfig wc = workload_from_opts(cli, ok, we);
        if (!ok) { std::cerr << "error: " << we << "\n"; return 2; }
        std::vector<ExperimentResult> results;
        std::vector<std::string> names;
        if (cli.opts.count("allocators")) { std::string s = cli.opts.at("allocators"); std::string cur; for (char ch : s) { if (ch == ',') { if (!cur.empty()) names.push_back(cur); cur.clear(); } else cur += ch; } if (!cur.empty()) names.push_back(cur); }
        else names = { "system", "aligned", "fixed_pool", "size_class_pool", "arena", "free_list", "buddy", "segregated_fit" };
        std::vector<WeightDimension> weights;
        if (cli.opts.count("weights") && !parse_weights(cli.opts.at("weights"), weights)) { std::cerr << "error: --weights takes name=number,name=number\n"; return 2; }
        if (Error e = check_weights(weights)) { std::cerr << "error: " << e.message << "\n"; return 2; }
        Trace trace;
        if (Error e = generate_workload(wc, trace)) { std::cerr << "error: workload generation: " << e.message << "\n"; return 1; }
        int status = 0;
        for (const std::string& n : names) {
            auto alloc = make_allocator(n); if (!alloc) { std::cerr << "error: unknown allocator: " << n << "\n"; return 2; }
            ExperimentConfig ec; ec.verify_payload = true;
            results.push_back(run_replay(*alloc, trace, ec, make_provenance(ALLOCATOR_LAB_BUILD_CONFIG)));
            status |= verdict(results.back());
        }
        ComparisonReport rep = build_comparison(results);
        rep.workload_desc = workload_config_to_string(wc);
        rep.weights = weights;
        apply_weighted_score(rep);
        std::string out = json ? report_to_json(rep) : report_to_text(rep);
        std::cout << out;
        return write_output(output, out) | status;
    }

    if (cli.command == "trace-generate") {
        bool ok; std::string we;
        WorkloadConfig wc = workload_from_opts(cli, ok, we);
        if (!ok) { std::cerr << "error: " << we << "\n"; return 2; }
        Trace trace; Error ge = generate_workload(wc, trace);
        if (ge) { std::cerr << "error: " << ge.message << "\n"; return 1; }
        std::string path = cli.opts.count("trace") ? cli.opts.at("trace") : "trace.trace.json";
        Error se = save_trace_json(trace, path);
        if (se) { std::cerr << "error: " << se.message << "\n"; return 1; }
        std::cout << "wrote " << trace.entry_count() << "-entry trace to " << path << "\n";
        return 0;
    }

    if (cli.command == "inspect-trace") {
        std::string path = cli.opts.count("trace") ? cli.opts.at("trace") : "trace.trace.json";
        Trace trace; Error le = load_trace(path, trace);
        if (le) { std::cerr << "error: " << le.message << "\n"; return 1; }
        std::uint64_t alloc = 0, free = 0, realloc = 0;
        for (const auto& e : trace.entries) { if (e.op == TraceOperationType::Allocate) ++alloc; else if (e.op == TraceOperationType::Free) ++free; else if (e.op == TraceOperationType::Reallocate) ++realloc; }
        std::cout << "trace: " << path << " version=" << trace.version << " seed=" << trace.seed
                  << " entries=" << trace.entry_count() << " alloc=" << alloc << " free=" << free << " realloc=" << realloc << "\n";
        return 0;
    }

    if (cli.command == "trace-replay" || cli.command == "trace-capture") {
        std::string path = cli.opts.count("trace") ? cli.opts.at("trace") : "trace.trace.json";
        const bool capture = cli.command == "trace-capture";
        if (capture && output.empty()) { std::cerr << "error: trace-capture needs --output for the trace with the outcomes\n"; return 2; }
        Trace trace; Error le = load_trace(path, trace);
        if (le) { std::cerr << "error: " << le.message << "\n"; return 1; }
        std::string aname = cli.opts.count("allocator") ? cli.opts.at("allocator") : "system";
        auto alloc = make_allocator(aname);
        if (!alloc) { std::cerr << "error: unknown allocator: " << aname << "\n"; return 2; }
        Trace captured;
        ExperimentConfig ec; ec.verify_payload = true; ec.capture = capture ? &captured : nullptr;
        ExperimentResult res = run_replay(*alloc, trace, ec, make_provenance(ALLOCATOR_LAB_BUILD_CONFIG));
        const std::string out = json ? result_to_json(res) : result_to_text(res);
        std::cout << out;
        int written = 0;
        if (!capture) written = write_output(output, out);
        else if (Error e = save_trace_json(captured, output)) { std::cerr << "error: " << e.message << "\n"; written = 1; }
        return verdict(res) | written;
    }

    if (cli.command == "concurrency") {
        bool ok; std::string we;
        WorkloadConfig wc = workload_from_opts(cli, ok, we);
        if (!ok) { std::cerr << "error: " << we << "\n"; return 2; }
        wc.threads = 8;
        if (!cli.opts.count("ops")) wc.operations = 400000;
        if (!cli.opts.count("max-size")) wc.max_size = std::max<std::size_t>(65536, wc.min_size);
        std::string aname = cli.opts.count("allocator") ? cli.opts.at("allocator") : "system";
        if (!make_allocator(aname)) { std::cerr << "error: unknown allocator: " << aname << "\n"; return 2; }
        Trace trace;
        if (Error e = generate_workload(wc, trace)) { std::cerr << "error: workload generation: " << e.message << "\n"; return 1; }
        std::cout << "thread scaling for " << aname << "\n";
        for (std::uint32_t t : { (std::uint32_t)1, (std::uint32_t)2, (std::uint32_t)4, (std::uint32_t)8 }) {
            auto alloc2 = make_allocator(aname);
            ExperimentConfig ec; ec.verify_payload = false;
            ExperimentResult res = run_concurrent(*alloc2, trace, ec, t, make_provenance(ALLOCATOR_LAB_BUILD_CONFIG));
            if (verdict(res) != 0) return 1;
            std::cout << "  threads=" << t << " ops/s=" << res.throughput.ops_per_sec() << " p99=" << res.alloc_latency.p99 << "\n";
        }
        return 0;
    }

    if (cli.command == "cuda" || cli.command == "pinned") {
        bool is_cuda = cli.command == "cuda";
        BackendProbe probe;
        for (auto& b : probe_backends()) if (b.name == (is_cuda ? "cuda" : "pinned")) probe = b;
        std::cout << (is_cuda ? "cuda" : "pinned") << " backend supported=" << probe.supported << " reason=" << probe.reason << "\n";
        auto alloc = make_allocator(is_cuda ? "cuda" : "pinned");
        if (alloc && alloc->capabilities().supports_allocate) {
            for (int i = 0; i < 5; ++i) {
                AllocationRequest req; req.size = 64u << 20; req.domain = is_cuda ? MemoryDomain::Device : MemoryDomain::Pinned;
                AllocationResult r = alloc->allocate(req);
                if (r.error.ok()) { std::cout << "  alloc[" << i << "] ok size=" << r.size << "\n"; alloc->free(r.id); }
                else { std::cout << "  alloc[" << i << "] failed: " << r.error.message << "\n"; return 1; }
            }
            alloc->shutdown();
        } else std::cout << "  backend unavailable\n";
        return 0;
    }

    if (cli.command == "explain") {
        bool ok; std::string we;
        WorkloadConfig wc = workload_from_opts(cli, ok, we);
        if (!ok) { std::cerr << "error: " << we << "\n"; return 2; }
        std::vector<ExperimentResult> results;
        for (const char* n : { "system", "arena", "buddy", "free_list" }) {
            auto alloc = make_allocator(n); if (!alloc) continue;
            Trace trace;
            if (Error e = generate_workload(wc, trace)) { std::cerr << "error: workload generation: " << e.message << "\n"; return 1; }
            ExperimentConfig ec; ec.verify_payload = true;
            results.push_back(run_replay(*alloc, trace, ec, make_provenance(ALLOCATOR_LAB_BUILD_CONFIG)));
        }
        std::cout << explain_comparison(results, workload_config_to_string(wc));
        return 0;
    }

    std::cerr << "error: unknown command: " << cli.command << "\n" << usage();
    return 2;
}

int main(int argc, char** argv) {
    try { return run(argc, argv); }
    catch (const std::exception& e) { std::cerr << "error: " << e.what() << "\n"; return 1; }
}
