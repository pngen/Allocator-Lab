#pragma once

// Allocator Lab 1.0.0
// Arena / bump allocator: monotonic allocation with reset semantics.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "allocator_lab/detail/allocator_base.hpp"

namespace allocator_lab {

/// Allocations are never freed one by one. reset() releases all backing; nothing handed
/// out before it may be used after it.
class ArenaAllocator : public detail::AllocatorBase {
public:
    ArenaAllocator(std::size_t block_size = 4u * 1024 * 1024, std::size_t max_bytes = size_t(-1),
                   std::string name = "arena", std::uint64_t field_id = 0)
        : AllocatorBase(field_id, std::move(name), AllocatorKind::Arena), block_size_(block_size ? block_size : 4u * 1024 * 1024) {
        set_limit(max_bytes);
        AllocatorCapabilities c;
        c.supports_free = c.allows_per_object_free = false;
        c.supports_reset = true;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.max_alignment = 4096;
        c.max_allocation_size = bounds_.max_allocation_size;
        c.domains = { MemoryDomain::Host };
        set_capabilities(std::move(c));
    }
    ~ArenaAllocator() override { shutdown(); }

protected:
    Error take(std::size_t size, Live& b) override {
        // The address is aligned, not only the size: the next multiple of the alignment
        // counted from the start of the block (blocks are 4096-aligned).
        std::size_t start = align_up(current_, b.alignment);
        if (blocks_.empty() || start > capacity_ || size > capacity_ - start) {
            const std::size_t bytes = size > block_size_ ? align_up(size, 4096) : block_size_;
            // The bound is on everything the arena holds, across all of its blocks.
            if (bytes > room()) return at_capacity();
            blocks_.reserve(blocks_.size() + 1);
            void* block = detail::aligned_alloc(bytes, 4096);
            if (!block) return out_of_memory();
            blocks_.push_back(static_cast<char*>(block));
            grew(bytes);
            current_ = start = 0; capacity_ = bytes;
        }
        alignment_waste_ += start - current_;
        b.address = blocks_.back() + start; b.size = size;
        current_ = start + size;
        return Error{};
    }
    Error give_back(Live&) override { return Error{}; }
    void release_all() noexcept override {
        for (char* b : blocks_) detail::aligned_free(b);
        blocks_.clear();
        current_ = capacity_ = 0;
    }

private:
    std::vector<char*> blocks_;                 // the last one is being filled
    std::size_t current_ = 0, capacity_ = 0;    // of the last block
    std::size_t block_size_;
};

} // namespace allocator_lab
