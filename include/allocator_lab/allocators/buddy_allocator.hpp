#pragma once

// Allocator Lab 1.0.0
// Buddy allocator: power-of-two split/coalesce over an aligned arena.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "allocator_lab/detail/allocator_base.hpp"

namespace allocator_lab {

/// One arena of 2^arena_log2 bytes, acquired by the first allocation.
class BuddyAllocator : public detail::AllocatorBase {
public:
    BuddyAllocator(std::size_t arena_log2 = 24, std::string name = "buddy", std::uint64_t field_id = 0)
        : AllocatorBase(field_id, std::move(name), AllocatorKind::Buddy), max_order_(arena_log2) {
        default_align_ = 16;
        AllocatorCapabilities c;
        c.supports_reset = true;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.max_alignment = 16;
        c.domains = { MemoryDomain::Host };
        if (arena_log2 < min_order || arena_log2 > 36) {
            set_capabilities(std::move(c));
            set_unavailable(make_error(ErrorCode::invalid_config, "the arena must have between 2^5 and 2^36 bytes"));
            return;
        }
        arena_size_ = std::size_t{1} << max_order_;
        free_.resize(max_order_ + 1);
        c.max_allocation_size = arena_size_ - header_size;
        set_capabilities(std::move(c));
    }
    ~BuddyAllocator() override { shutdown(); }

protected:
    Error take(std::size_t size, Live& live) override {
        if (!arena_) {
            if (arena_size_ > room()) return at_capacity();
            arena_ = static_cast<char*>(detail::aligned_alloc(arena_size_, 4096));
            if (!arena_) return out_of_memory();
            grew(arena_size_);
            put(arena_, max_order_, false);
        }
        const std::size_t order = std::max<std::size_t>(min_order, static_cast<std::size_t>(log2_ceil(header_size + size)));
        std::size_t found = order;
        while (found <= max_order_ && free_[found].empty()) ++found;
        if (found > max_order_) return at_capacity();
        char* block = *free_[found].begin();
        const bool used = header(block)->used;
        free_[found].erase(free_[found].begin());
        while (found > order) {
            --found;
            put(block + (std::size_t{1} << found), found, used);   // the upper half stays free
            ++splits_;
        }
        *header(block) = BHeader{ kMagicBusy, static_cast<std::uint32_t>(order), true };
        live.address = block + header_size; live.size = (std::size_t{1} << order) - header_size;
        live.alignment = 16; live.reused = used;
        return Error{};
    }

    Error give_back(Live& live) override {
        char* block = static_cast<char*>(live.address) - header_size;
        if (header(block)->magic != kMagicBusy) return make_error(ErrorCode::payload_integrity, "the header of the block was overwritten");
        std::size_t order = header(block)->order;
        while (order < max_order_) {
            char* buddy = arena_ + (static_cast<std::size_t>(block - arena_) ^ (std::size_t{1} << order));
            if (free_[order].erase(buddy) == 0) break;
            block = std::min(block, buddy);
            ++order; ++merges_;
        }
        put(block, order, true);
        return Error{};
    }

    void release_all() noexcept override {
        for (auto& f : free_) f.clear();
        detail::aligned_free(arena_);
        arena_ = nullptr;
    }

    void details(AllocatorStatistics& s) const override {
        s.split_count = splits_; s.merge_count = merges_;
        std::uint64_t free_bytes = 0, largest = 0, count = 0;
        for (std::size_t o = 0; o < free_.size(); ++o) {
            if (free_[o].empty()) continue;
            largest = std::uint64_t{1} << o;
            free_bytes += largest * free_[o].size(); count += free_[o].size();
        }
        s.fragmentation.free_bytes = free_bytes; s.fragmentation.largest_free_span = largest; s.fragmentation.free_span_count = count;
        s.fragmentation.external_observable = true;
        if (free_bytes) s.fragmentation.external_fragmentation = 1.0 - static_cast<double>(largest) / static_cast<double>(free_bytes);
    }

private:
    static constexpr std::size_t header_size = 16;
    static constexpr std::size_t min_order = 5;
    static constexpr std::uint64_t kMagicFree = 0xB0DDF0E0ULL;
    static constexpr std::uint64_t kMagicBusy = 0xB0D0B0D0ULL;
    struct BHeader { std::uint64_t magic; std::uint32_t order; bool used; };   // used: handed out before
    static_assert(sizeof(BHeader) <= header_size);

    static BHeader* header(char* block) { return reinterpret_cast<BHeader*>(block); }
    void put(char* block, std::size_t order, bool used) {
        *header(block) = BHeader{ kMagicFree, static_cast<std::uint32_t>(order), used };
        free_[order].insert(block);
    }

    std::vector<std::set<char*>> free_;   // by order
    char* arena_ = nullptr;
    std::size_t arena_size_ = 0, max_order_;
    std::uint64_t splits_ = 0, merges_ = 0;
};

} // namespace allocator_lab
