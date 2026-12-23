#pragma once

// Allocator Lab 1.0.0
// Segregated-fit experimental allocator: bounded segregated free lists by
// size class, with splitting and NO coalescing (so fragmentation is visible).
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

class SegregatedAllocator : public detail::AllocatorBase {
public:
    SegregatedAllocator(std::size_t superblock_size = 128u * 1024, std::size_t max_bytes = size_t(-1),
                        std::string name = "segregated_fit", std::uint64_t field_id = 0)
        : AllocatorBase(field_id, std::move(name), AllocatorKind::SegregatedFit),
          // Zero means the default, and more than the lab allows means all of that. Blocks
          // lie at multiples of 16.
          superblock_size_(align_up(static_cast<std::size_t>(std::min<std::uint64_t>(superblock_size ? superblock_size : 128u * 1024, bounds_.max_total_reserved_bytes)), 16)),
          bins_(static_cast<std::size_t>(log2_ceil(superblock_size_)) + 1) {
        set_limit(max_bytes);
        AllocatorCapabilities c;
        c.supports_reset = true;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.is_experimental = true;
        c.max_alignment = detail::default_alignment;
        c.max_allocation_size = bounds_.max_allocation_size;
        c.domains = { MemoryDomain::Host };
        c.notes = "experimental segregated-fit; no coalescing (fragmentation explicit)";
        set_capabilities(std::move(c));
    }
    ~SegregatedAllocator() override { shutdown(); }

protected:
    Error take(std::size_t size, Live& live) override {
        const std::size_t need = header_size + align_up(size, 16);
        Block* b = find_and_split(need);
        if (!b) {
            const std::size_t bytes = backing_size(need, superblock_size_);
            if (bytes < need) return at_capacity();
            superblocks_.reserve(superblocks_.size() + 1);
            void* mem = detail::system_alloc(bytes);
            if (!mem) return out_of_memory();
            superblocks_.push_back(mem);
            grew(bytes);
            Block* first = static_cast<Block*>(mem);
            *first = Block{ kFresh, bytes };
            insert(first);
            b = find_and_split(need);
        }
        live.address = reinterpret_cast<char*>(b) + header_size; live.size = b->size - header_size;
        live.reused = b->state == kUsed;
        b->state = kBusy;
        return Error{};
    }

    Error give_back(Live& live) override {
        Block* b = reinterpret_cast<Block*>(static_cast<char*>(live.address) - header_size);
        if (b->state != kBusy) return make_error(ErrorCode::payload_integrity, "the header of the block was overwritten");
        insert(b);
        b->state = kUsed;
        return Error{};
    }

    void release_all() noexcept override {
        for (void* sb : superblocks_) detail::system_free(sb);
        superblocks_.clear();
        for (auto& bin : bins_) bin.clear();
    }

    void details(AllocatorStatistics& s) const override {
        s.split_count = splits_; s.search_depth_total = scanned_;
        std::uint64_t free_bytes = 0, largest = 0, count = 0;
        for (const auto& bin : bins_) for (const Block* b : bin) {
            free_bytes += b->size; ++count; largest = std::max<std::uint64_t>(largest, b->size);
        }
        s.fragmentation.free_bytes = free_bytes; s.fragmentation.largest_free_span = largest; s.fragmentation.free_span_count = count;
        s.fragmentation.external_observable = true;
        if (free_bytes) s.fragmentation.external_fragmentation = 1.0 - static_cast<double>(largest) / static_cast<double>(free_bytes);
    }

private:
    static constexpr std::size_t header_size = 16;
    static constexpr std::size_t min_block = header_size + 16;
    static constexpr std::uint64_t kFresh = 0x5E6AFAF0ULL, kUsed = 0x5E6AFAF2ULL, kBusy = 0x5E6AFAF1ULL;
    struct Block { std::uint64_t state; std::size_t size; };
    // The payload starts right after the header: nothing of Block may reach into it.
    static_assert(sizeof(Block) <= header_size);

    // Blocks larger than the nominal superblock all live in the last bin.
    std::size_t bin_of(std::size_t size) const { return std::min<std::size_t>(static_cast<std::size_t>(log2_ceil(size)), bins_.size() - 1); }
    void insert(Block* b) { bins_[bin_of(b->size)].push_back(b); }

    Block* find_and_split(std::size_t need) {
        for (std::size_t bin = bin_of(need); bin < bins_.size(); ++bin) {
            auto& list = bins_[bin];
            for (std::size_t i = list.size(); i-- > 0;) {
                ++scanned_;
                Block* b = list[i];
                if (b->size < need) continue;
                list[i] = list.back(); list.pop_back();
                if (b->size - need >= min_block) {
                    Block* rest = reinterpret_cast<Block*>(reinterpret_cast<char*>(b) + need);
                    *rest = Block{ b->state, b->size - need };
                    b->size = need;
                    insert(rest);
                    ++splits_;
                }
                return b;
            }
        }
        return nullptr;
    }

    std::size_t superblock_size_;
    std::vector<std::vector<Block*>> bins_;   // by the power of two that covers the size
    std::vector<void*> superblocks_;
    std::uint64_t splits_ = 0, scanned_ = 0;
};

} // namespace allocator_lab
