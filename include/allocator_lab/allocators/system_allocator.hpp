#pragma once

// Allocator Lab 1.0.0
// Direct system allocator: std::malloc / std::free / std::realloc.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>

#include "allocator_lab/detail/allocator_base.hpp"

namespace allocator_lab {

class SystemAllocator : public detail::AllocatorBase {
public:
    explicit SystemAllocator(std::string name = "system", std::uint64_t field_id = 0)
        : AllocatorBase(field_id, std::move(name), AllocatorKind::System) {
        reuse_observable_ = backing_observable_ = false;
        AllocatorCapabilities c;
        c.supports_reallocate = true;
        c.is_thread_safe = true;
        c.max_alignment = detail::default_alignment;
        c.max_allocation_size = bounds_.max_allocation_size;
        c.domains = { MemoryDomain::Host };
        set_capabilities(std::move(c));
    }
    ~SystemAllocator() override { shutdown(); }

protected:
    Error take(std::size_t size, Live& b) override {
        b.address = detail::system_alloc(size); b.size = size;
        return b.address ? Error{} : out_of_memory();
    }
    Error give_back(Live& b) override { detail::system_free(b.address); return Error{}; }
    Error resize(std::size_t size, std::size_t align, Live& b) override {
        void* p = std::realloc(b.address, size);
        if (!p) return out_of_memory();   // the original block is untouched
        b.address = p; b.size = size; b.alignment = align;
        return Error{};
    }
};

} // namespace allocator_lab
