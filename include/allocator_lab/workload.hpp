#pragma once

// Allocator Lab 1.0.0
// Workload configuration, size/lifetime distributions, and deterministic generation.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "allocator_lab/types.hpp"
#include "allocator_lab/trace.hpp"
#include "allocator_lab/error.hpp"

namespace allocator_lab {

// -------------------------------------------------------------------------
// Distributions
// -------------------------------------------------------------------------

enum class SizeDistribution : std::uint8_t {
    Fixed = 0,           ///< Always max_size.
    Uniform = 1,
    LogUniform = 2,      ///< Every power of two between min and max equally often.
    Geometric = 3,       ///< min_size doubled k times, each k half as often as the one before.
    Bimodal = 4,         ///< min_size (70 %) or max_size.
    MultiModal = 5,      ///< One of multimodal_peaks, or two small modes without any.
    PowerLaw = 6,        ///< Density falls with the square of the size: many small, few large.
    Histogram = 7,       ///< size_histogram weighs log-spaced sizes from min to max.
    CallerSequence = 8,  ///< size_sequence in its order, again from the start at its end.
};

enum class LifetimeDistribution : std::uint8_t {
    Immediate = 0,
    Short = 1,
    Medium = 2,
    Long = 3,
    Mixed = 4,
    Fixed = 5,
    Random = 6,          ///< Between lifetime_min and lifetime_max.
    PhaseBound = 7,      ///< Until the current phase (warm-up, steady, cooldown) ends.
    CallerProvided = 8,  ///< lifetime_sequence in its order; like Random without one.
};

enum class AlignmentDistribution : std::uint8_t {
    Natural = 0,
    Fixed = 1,
    UniformPow2 = 2,
};

// Which allocation goes when the generator frees one. Lifetimes matter for ByLifetime:
// the allocation whose lifetime ends first goes first. When to free follows from
// live_target, not from the lifetimes.
enum class FreeOrder : std::uint8_t {
    Fifo = 0,
    Lifo = 1,
    Random = 2,
    ByLifetime = 3,
};

// -------------------------------------------------------------------------
// Workload configuration
// -------------------------------------------------------------------------

struct WorkloadConfig {
    std::string name;

    // Operation budget: number of trace entries the generator emits, not counting the
    // frees of release_to_zero.
    std::uint64_t operations = 100000;
    // Target peak live allocations the generator steers toward.
    std::uint64_t live_target = 1024;

    // Size range and distribution.
    std::size_t min_size = 16;
    std::size_t max_size = 8 * 1024 * 1024;
    SizeDistribution size_dist = SizeDistribution::LogUniform;
    std::vector<std::size_t> size_histogram;   // weights for Histogram
    std::vector<std::size_t> size_sequence;    // for CallerSequence; min and max do not apply
    std::vector<std::size_t> multimodal_peaks; // for MultiModal; between min and max

    // Alignment.
    AlignmentDistribution alignment_dist = AlignmentDistribution::Natural;
    std::vector<std::size_t> alignments;       // for Fixed alignment set

    // Operation mix.
    double alloc_free_ratio = 1.0;   // 0..4: allocations per free around the live target
    double realloc_fraction = 0.05;  // 0..0.9: fraction of steps at the target that reallocate
    double burstiness = 0.0;         // 0..1: how often a burst goes up to 25 % over the target

    // Lifetime.
    LifetimeDistribution lifetime_dist = LifetimeDistribution::Short;
    std::uint64_t fixed_lifetime_steps = 256;
    std::uint64_t lifetime_min = 16;
    std::uint64_t lifetime_max = 4096;
    std::uint64_t short_mean = 64;
    std::uint64_t medium_mean = 512;
    std::uint64_t long_mean = 8192;
    std::vector<std::uint64_t> lifetime_sequence;   // for CallerProvided

    // Reuse / locality.
    double temporal_locality = 0.0;    // prob of repeating one of the last eight sizes
    double object_reuse_prob = 0.0;    // prob of reusing a freed id
    // The tag of an allocation is its class: 70 % fall into the hot classes 0..hot-1, the
    // others into the cold classes after them.
    std::uint32_t hot_class_count = 8;
    std::uint32_t cold_class_count = 4;

    // Domain / concurrency.
    MemoryDomain domain = MemoryDomain::Host;
    std::uint32_t threads = 1;
    // Pairs of workers in which one allocates and the other frees: workers 0 and 1, 2 and
    // 3, and so on. The remaining workers free what they allocated.
    std::uint32_t producer_consumer_count = 0;
    std::uint64_t working_set_target = 0;   // live bytes to stay at; 0 = no such target
    FreeOrder free_order = FreeOrder::ByLifetime;

    // Phases (fractions of operations, summed should be <= 1.0).
    double warmup_fraction = 0.10;
    double cooldown_fraction = 0.10;
    bool release_to_zero = true;

    // Determinism.
    std::uint64_t seed = 0x9E3779B97F4A7C15ULL;
};

// -------------------------------------------------------------------------
// Generator
// -------------------------------------------------------------------------

// Fill defaults (0 where 0 means nothing) and bring fractions into their range. A config
// that contradicts itself or exceeds the bounds of the lab is an error.
Error sanitize_workload_config(const WorkloadConfig& in, WorkloadConfig& out);

// Deterministically generate an allocation trace from a validated config.
// Output trace seed is the config seed; generation is fully reproducible.
Error generate_workload(const WorkloadConfig& config, Trace& out);

// Stable one-line description of a config (for provenance / reports). Configs that
// generate different traces have different descriptions.
std::string workload_config_to_string(const WorkloadConfig& config);

} // namespace allocator_lab
