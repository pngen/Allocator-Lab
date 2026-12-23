#pragma once

// Allocator Lab 1.0.0
// Fixed-size object pool with reuse tracking and bounded growth.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>

#include "allocator_lab/detail/slot_blocks.hpp"

namespace allocator_lab {

/// `capacity` objects of up to `object_size` bytes, taken from the system in blocks of
/// eight. trim() returns the blocks that hold no object.
class FixedPool : public detail::AllocatorBase {
public:
    FixedPool(std::size_t object_size, std::size_t capacity, std::size_t alignment = 64,
              std::string name = "fixed_pool", std::uint64_t field_id = 0)
        : AllocatorBase(field_id, std::move(name), AllocatorKind::FixedPool),
          object_size_(object_size), capacity_(capacity) {
        AllocatorCapabilities c;
        c.supports_reset = c.supports_trim = true;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.max_alignment = default_align_ = alignment;
        c.max_allocation_size = object_size;
        c.domains = { MemoryDomain::Host };
        set_capabilities(std::move(c));
        if (object_size == 0 || object_size > bounds_.max_allocation_size)
            set_unavailable(make_error(ErrorCode::invalid_config, "pool object size is not usable"));
        else if (!is_power_of_two(alignment) || alignment > (std::size_t{1} << 30))
            set_unavailable(make_error(ErrorCode::invalid_config, "pool alignment must be a power of two"));
        else
            slots_.configure(align_up(object_size, std::max(alignment, detail::default_alignment)), std::max(alignment, detail::default_alignment));
    }
    ~FixedPool() override { shutdown(); }

protected:
    Error take(std::size_t, Live& b) override {
        if (!slots_.has_free()) {
            if (slots_.total() >= capacity_) return at_capacity();
            // The last block is as large as the capacity still allows.
            const std::size_t n = std::min<std::size_t>(8, capacity_ - slots_.total());
            if (n * slots_.stride() > room()) return at_capacity();
            if (!slots_.grow(n)) return out_of_memory();
            grew(n * slots_.stride());
        }
        b.address = slots_.take(b.reused); b.size = object_size_; b.alignment = default_align_;
        return Error{};
    }
    Error give_back(Live& b) override { slots_.give_back(b.address); return Error{}; }
    Error release_unused() override { shrank(slots_.release_unused()); return Error{}; }
    void release_all() noexcept override { slots_.clear(); }
    void details(AllocatorStatistics& s) const override { s.reuse.same_size_reuse = s.reuse.reuse_count; }

private:
    std::size_t object_size_, capacity_;
    detail::SlotBlocks slots_;
};

} // namespace allocator_lab
