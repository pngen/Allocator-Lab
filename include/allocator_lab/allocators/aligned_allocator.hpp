#pragma once

// Allocator Lab 1.0.0
// Explicitly aligned allocator over system memory.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

#include "allocator_lab/detail/allocator_base.hpp"

namespace allocator_lab {

class AlignedAllocator : public detail::AllocatorBase {
public:
    explicit AlignedAllocator(std::size_t max_align = 4096, std::string name = "aligned", std::uint64_t field_id = 0)
        : AllocatorBase(field_id, std::move(name), AllocatorKind::Aligned) {
        reuse_observable_ = backing_observable_ = false;
        AllocatorCapabilities c;
        c.supports_reallocate = true;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.max_alignment = max_align;
        c.max_allocation_size = bounds_.max_allocation_size;
        c.domains = { MemoryDomain::Host, MemoryDomain::Aligned };
        set_capabilities(std::move(c));
    }
    ~AlignedAllocator() override { shutdown(); }

protected:
    Error take(std::size_t size, Live& b) override {
        b.address = allocate_aligned(size, b.alignment); b.size = size;
        return b.address ? Error{} : out_of_memory();
    }
    Error give_back(Live& b) override { detail::aligned_free(b.address); return Error{}; }
    Error resize(std::size_t size, std::size_t align, Live& b) override {
        void* p = allocate_aligned(size, align);
        if (!p) return out_of_memory();   // the original block is untouched
        std::memcpy(p, b.address, std::min(size, b.size));
        detail::aligned_free(b.address);
        b.address = p; b.size = size; b.alignment = align;
        return Error{};
    }

private:
    static void* allocate_aligned(std::size_t size, std::size_t align) {
        return detail::aligned_alloc(size, std::max(align, detail::default_alignment));
    }
};

} // namespace allocator_lab
