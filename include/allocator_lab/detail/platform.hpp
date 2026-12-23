#pragma once

// Allocator Lab 1.0.0
// Platform memory helpers: system and aligned allocation, fill patterns.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#if defined(_WIN32)
  #include <malloc.h>
#endif

namespace allocator_lab::detail {

inline void* system_alloc(std::size_t size) noexcept { return std::malloc(size); }
inline void system_free(void* p) noexcept { std::free(p); }

/// Allocate with explicit alignment. align must be a power of two of at least 16.
inline void* aligned_alloc(std::size_t size, std::size_t align) noexcept {
#if defined(_WIN32)
    return _aligned_malloc(size, align);
#else
    void* p = nullptr;
    return posix_memalign(&p, align, size) == 0 ? p : nullptr;
#endif
}

inline void aligned_free(void* p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}

// Natural alignment used by std::malloc on this platform.
constexpr std::size_t default_alignment = alignof(std::max_align_t) > 16 ? alignof(std::max_align_t) : 16;

// Deterministic non-zero patterns, used to expose stale reuse.
constexpr std::uint8_t kPoisonAllocByte = 0xAB;
constexpr std::uint8_t kPoisonFreeByte = 0xCD;
constexpr std::uint8_t kCanaryByte = 0x77;

} // namespace allocator_lab::detail
