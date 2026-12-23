#pragma once

// Allocator Lab 1.0.0
// Slab allocator: page-backed fixed-category allocation with slab recycling.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>

#include "allocator_lab/detail/slot_blocks.hpp"

namespace allocator_lab {

/// Objects of up to `object_size` bytes in pages of `page_size`, each with a header of
/// 64 bytes. trim() returns the pages that hold no object.
class SlabAllocator : public detail::AllocatorBase {
public:
    SlabAllocator(std::size_t object_size, std::size_t page_size = 4096, std::size_t max_bytes = size_t(-1),
                  std::string name = "slab", std::uint64_t field_id = 0)
        : AllocatorBase(field_id, std::move(name), AllocatorKind::Slab), object_size_(object_size), page_size_(page_size) {
        default_align_ = 16;
        set_limit(max_bytes);
        AllocatorCapabilities c;
        c.supports_trim = c.supports_reset = true;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.max_alignment = 16;
        c.max_allocation_size = object_size;
        c.domains = { MemoryDomain::Host };
        set_capabilities(std::move(c));
        // A slab is one power-of-two page with room for at least one whole slot after its
        // header. Anything else cannot hold an object and is refused.
        if (object_size == 0 || !is_power_of_two(page_size) || page_size <= header_size ||
            object_size > page_size - header_size || align_up(object_size, 16) > page_size - header_size) {
            set_unavailable(make_error(ErrorCode::invalid_config, "slab page cannot hold an object of this size"));
            return;
        }
        slabs_.configure(align_up(object_size, 16), page_size, header_size);
    }
    ~SlabAllocator() override { shutdown(); }

protected:
    Error take(std::size_t, Live& b) override {
        if (!slabs_.has_free()) {
            if (page_size_ > room()) return at_capacity();
            if (!slabs_.grow((page_size_ - header_size) / slabs_.stride(), page_size_)) return out_of_memory();
            grew(page_size_);
        }
        b.address = slabs_.take(b.reused); b.size = object_size_; b.alignment = 16;
        return Error{};
    }
    Error give_back(Live& b) override { slabs_.give_back(b.address); return Error{}; }
    Error release_unused() override { shrank(slabs_.release_unused()); return Error{}; }
    void release_all() noexcept override { slabs_.clear(); }
    void details(AllocatorStatistics& s) const override { s.reuse.same_size_reuse = s.reuse.reuse_count; }

private:
    static constexpr std::size_t header_size = 64;
    std::size_t object_size_, page_size_;
    detail::SlotBlocks slabs_;
};

} // namespace allocator_lab
