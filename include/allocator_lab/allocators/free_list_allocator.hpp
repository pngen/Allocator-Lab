#pragma once

// Allocator Lab 1.0.0
// Free-list allocator: variable-size blocks with splitting and
// boundary-tag coalescing. Superblock-backed and thread-safe.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "allocator_lab/detail/allocator_base.hpp"

namespace allocator_lab {

/// First fit over one free list. trim() returns the superblocks that are free as a whole.
class FreeListAllocator : public detail::AllocatorBase {
public:
    FreeListAllocator(std::size_t superblock_size = 256u * 1024, std::size_t max_bytes = size_t(-1),
                      std::string name = "free_list", std::uint64_t field_id = 0)
        : AllocatorBase(field_id, std::move(name), AllocatorKind::FreeList),
          // Zero means the default, and more than the lab allows means all of that. Blocks
          // lie at multiples of 16.
          superblock_size_(align_up(static_cast<std::size_t>(std::min<std::uint64_t>(superblock_size ? superblock_size : 256u * 1024, bounds_.max_total_reserved_bytes)), 16)) {
        set_limit(max_bytes);
        AllocatorCapabilities c;
        c.supports_trim = c.supports_reset = true;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.max_alignment = detail::default_alignment;
        c.max_allocation_size = bounds_.max_allocation_size;
        c.domains = { MemoryDomain::Host };
        set_capabilities(std::move(c));
    }
    ~FreeListAllocator() override { shutdown(); }

protected:
    Error take(std::size_t size, Live& live) override {
        const std::size_t need = header_size + align_up(size, 16) + footer_size;
        Block* b = find_and_split(need);
        if (!b) {
            const std::size_t bytes = backing_size(need, superblock_size_);
            if (bytes < need) return at_capacity();
            superblocks_.reserve(superblocks_.size() + 1);
            void* mem = detail::system_alloc(bytes);
            if (!mem) return out_of_memory();
            Block* first = static_cast<Block*>(mem);
            superblocks_.push_back(first);
            grew(bytes);
            *first = Block{ kMagicFree, bytes, false, false, free_head_, first, bytes };
            set_busy(first, false);
            free_head_ = first;
            b = find_and_split(need);
        }
        live.address = ptr_of(b); live.size = b->size - header_size - footer_size;
        live.reused = std::exchange(b->used, true);
        return Error{};
    }

    Error give_back(Live& live) override {
        Block* b = reinterpret_cast<Block*>(static_cast<char*>(live.address) - header_size);
        if (b->magic != kMagicBusy) return make_error(ErrorCode::payload_integrity, "the header of the block was overwritten");
        b->magic = kMagicFree;
        set_busy(b, false);
        coalesce(b);
        return Error{};
    }

    Error release_unused() override {
        for (auto it = superblocks_.begin(); it != superblocks_.end();) {
            Block* first = *it;
            if (first->magic != kMagicFree || first->size != first->arena_total) { ++it; continue; }
            unlink(first);
            shrank(first->arena_total);
            detail::system_free(first);
            it = superblocks_.erase(it);
        }
        return Error{};
    }

    void release_all() noexcept override {
        for (Block* b : superblocks_) detail::system_free(b);
        superblocks_.clear(); free_head_ = nullptr;
    }

    void details(AllocatorStatistics& s) const override {
        s.split_count = splits_; s.merge_count = merges_; s.search_depth_total = scanned_;
        std::uint64_t free_bytes = 0, largest = 0, count = 0;
        for (const Block* b = free_head_; b; b = b->next_free) {
            free_bytes += b->size; ++count; largest = std::max<std::uint64_t>(largest, b->size);
        }
        s.fragmentation.free_bytes = free_bytes; s.fragmentation.largest_free_span = largest; s.fragmentation.free_span_count = count;
        s.fragmentation.external_observable = true;
        if (free_bytes) s.fragmentation.external_fragmentation = 1.0 - static_cast<double>(largest) / static_cast<double>(free_bytes);
    }

private:
    static constexpr std::uint64_t kMagicFree = 0xF4E1F0F0ULL;
    static constexpr std::uint64_t kMagicBusy = 0xB5A5B5A5ULL;

    struct Block {
        std::uint64_t magic;
        std::size_t size;          // with header and footer
        bool busy;
        bool used;                 // some of it was handed out before
        Block* next_free;
        Block* arena_base;         // the first block of the superblock
        std::size_t arena_total;   // the size of the superblock, in its first block only
    };
    struct Footer { std::size_t size; bool busy; };
    static constexpr std::size_t header_size = 48;
    static constexpr std::size_t footer_size = 16;
    static constexpr std::size_t min_block = header_size + 16 + footer_size;
    // The payload starts right after the header: nothing of Block may reach into it.
    static_assert(sizeof(Block) <= header_size && sizeof(Footer) <= footer_size);

    static char* bytes_of(Block* b) { return reinterpret_cast<char*>(b); }
    static void* ptr_of(Block* b) { return bytes_of(b) + header_size; }
    static void set_busy(Block* b, bool busy) {
        b->busy = busy;
        *reinterpret_cast<Footer*>(bytes_of(b) + b->size - footer_size) = Footer{ b->size, busy };
    }

    Block* find_and_split(std::size_t need) {
        for (Block** link = &free_head_; *link; link = &(*link)->next_free) {
            ++scanned_;
            Block* b = *link;
            if (b->size < need) continue;
            *link = b->next_free;
            if (b->size - need >= min_block) {
                Block* rest = reinterpret_cast<Block*>(bytes_of(b) + need);
                *rest = Block{ kMagicFree, b->size - need, false, b->used, *link, b->arena_base, 0 };
                set_busy(rest, false);
                *link = rest;
                b->size = need;
                ++splits_;
            }
            b->magic = kMagicBusy;
            set_busy(b, true);
            return b;
        }
        return nullptr;
    }

    void coalesce(Block* b) {
        char* arena_end = bytes_of(b->arena_base) + b->arena_base->arena_total;
        Block* right = reinterpret_cast<Block*>(bytes_of(b) + b->size);
        if (bytes_of(right) < arena_end && right->magic == kMagicFree) {
            unlink(right);
            b->size += right->size;
            ++merges_;
        }
        if (b != b->arena_base) {
            const Footer* before = reinterpret_cast<const Footer*>(bytes_of(b) - footer_size);
            if (!before->busy) {
                Block* left = reinterpret_cast<Block*>(bytes_of(b) - before->size);
                unlink(left);
                left->size += b->size;
                left->used = true;
                b = left;
                ++merges_;
            }
        }
        set_busy(b, false);
        b->next_free = free_head_;
        free_head_ = b;
    }

    void unlink(Block* b) {
        Block** link = &free_head_;
        while (*link && *link != b) link = &(*link)->next_free;
        if (*link) *link = b->next_free;
    }

    std::vector<Block*> superblocks_;
    Block* free_head_ = nullptr;
    std::size_t superblock_size_;
    std::uint64_t splits_ = 0, merges_ = 0, scanned_ = 0;
};

} // namespace allocator_lab
