#pragma once

// Allocator Lab 1.0.0
// Blocks of equal slots, as the pools and the slab strategy use them.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <vector>

#include "allocator_lab/detail/allocator_base.hpp"

namespace allocator_lab::detail {

/// Slots of one size in blocks of system memory. A slot that was handed out before is
/// used again first; one that never was counts as fresh.
class SlotBlocks {
public:
    SlotBlocks() = default;
    SlotBlocks(const SlotBlocks&) = delete;
    SlotBlocks& operator=(const SlotBlocks&) = delete;
    SlotBlocks(SlotBlocks&&) = default;
    ~SlotBlocks() { clear(); }

    /// `header` bytes at the start of each block stay unused.
    void configure(std::size_t stride, std::size_t align, std::size_t header = 0) { stride_ = stride; align_ = align; header_ = header; }
    std::size_t stride() const noexcept { return stride_; }
    std::size_t total() const noexcept { return total_; }
    bool has_free() const noexcept { return !with_used_.empty() || !with_fresh_.empty(); }

    /// One more block of n slots; `bytes` when its size is given and not n * stride.
    bool grow(std::size_t n, std::size_t bytes = 0) {
        if (bytes == 0) bytes = header_ + n * stride_;
        Block b;
        b.slots = n; b.bytes = bytes;
        b.used.reserve(n);
        char* base = static_cast<char*>(aligned_alloc(bytes, align_));
        if (!base) return false;
        try {
            with_fresh_.insert(base);
            blocks_.emplace(base, std::move(b));
        } catch (...) { with_fresh_.erase(base); aligned_free(base); throw; }
        total_ += n;
        return true;
    }

    void* take(bool& reused) {
        reused = !with_used_.empty();
        char* base = reused ? *with_used_.begin() : *with_fresh_.begin();
        Block& b = blocks_.at(base);
        char* slot;
        if (reused) {
            slot = b.used.back(); b.used.pop_back();
            if (b.used.empty()) with_used_.erase(base);
        } else {
            slot = base + header_ + b.touched++ * stride_;
            if (b.touched == b.slots) with_fresh_.erase(base);
        }
        ++b.live;
        return slot;
    }

    void give_back(void* p) {
        char* slot = static_cast<char*>(p);
        auto it = std::prev(blocks_.upper_bound(slot));   // the block that starts at or before it
        Block& b = it->second;
        if (b.used.empty()) with_used_.insert(it->first);
        b.used.push_back(slot);
        --b.live;
    }

    /// Return every block without a live slot; the bytes returned.
    std::uint64_t release_unused() {
        std::uint64_t bytes = 0;
        for (auto it = blocks_.begin(); it != blocks_.end();) {
            if (it->second.live != 0) { ++it; continue; }
            bytes += it->second.bytes; total_ -= it->second.slots;
            with_used_.erase(it->first); with_fresh_.erase(it->first);
            aligned_free(it->first);
            it = blocks_.erase(it);
        }
        return bytes;
    }

    void clear() noexcept {
        for (auto& kv : blocks_) aligned_free(kv.first);
        blocks_.clear(); with_used_.clear(); with_fresh_.clear();
        total_ = 0;
    }

private:
    struct Block {
        std::size_t slots = 0, bytes = 0;
        std::size_t touched = 0;     // slots handed out at least once, from the front
        std::size_t live = 0;
        std::vector<char*> used;     // slots that were handed out and came back
    };
    std::size_t stride_ = 0, align_ = 0, header_ = 0, total_ = 0;
    std::map<char*, Block> blocks_;
    std::set<char*> with_used_, with_fresh_;   // blocks that have such slots
};

} // namespace allocator_lab::detail
