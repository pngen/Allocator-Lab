#pragma once

// Allocator Lab 1.0.0
// Size-class pool: several bounded size classes with per-class tracking.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "allocator_lab/detail/slot_blocks.hpp"

namespace allocator_lab {

/// Serves a request from the smallest class that holds it. trim() returns the blocks
/// that hold no object.
class SizeClassPool : public detail::AllocatorBase {
public:
    explicit SizeClassPool(std::vector<std::size_t> classes = default_classes(), std::size_t max_bytes = size_t(-1),
                           std::string name = "size_class_pool", std::uint64_t field_id = 0)
        : AllocatorBase(field_id, std::move(name), AllocatorKind::SizeClassPool), class_sizes_(std::move(classes)) {
        std::sort(class_sizes_.begin(), class_sizes_.end());
        class_sizes_.erase(std::unique(class_sizes_.begin(), class_sizes_.end()), class_sizes_.end());
        default_align_ = 16;
        set_limit(max_bytes);
        AllocatorCapabilities c;
        c.supports_trim = c.supports_reset = true;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.max_alignment = 256;
        c.max_allocation_size = class_sizes_.empty() ? 0 : class_sizes_.back();
        c.domains = { MemoryDomain::Host };
        set_capabilities(std::move(c));
        if (class_sizes_.empty() || class_sizes_.front() == 0 || class_sizes_.back() > bounds_.max_allocation_size) {
            set_unavailable(make_error(ErrorCode::invalid_config, "size classes must be given and lie between 1 and the largest allocation size"));
            return;
        }
        for (std::size_t size : class_sizes_) {
            Class k;
            const std::size_t stride = round_up_pow2(std::max<std::size_t>(size, 16));
            k.slots.configure(stride, std::min<std::size_t>(stride, 256));
            classes_.push_back(std::move(k));
        }
    }
    ~SizeClassPool() override { shutdown(); }

    const std::vector<std::size_t>& class_sizes() const { return class_sizes_; }
    std::uint64_t class_alloc_count(std::size_t i) const {
        std::lock_guard lock(mutex_);
        return i < classes_.size() ? classes_[i].alloc_count : 0;
    }

protected:
    Error take(std::size_t size, Live& b) override {
        // A slot is aligned to its stride (up to 256), so the class must be at least as
        // large as the alignment that was asked for.
        const auto it = std::lower_bound(class_sizes_.begin(), class_sizes_.end(), std::max(size, b.alignment));
        if (it == class_sizes_.end()) return make_error(ErrorCode::size_too_large, "no size class covers request");
        b.slot = static_cast<std::size_t>(it - class_sizes_.begin());
        Class& k = classes_[b.slot];
        if (!k.slots.has_free()) {
            // As many slots as the bound still allows, eight at most.
            const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(8, room() / k.slots.stride()));
            if (n == 0) return at_capacity();
            if (!k.slots.grow(n)) return out_of_memory();
            grew(n * k.slots.stride());
        }
        b.address = k.slots.take(b.reused); b.size = *it;
        b.alignment = std::min<std::size_t>(k.slots.stride(), 256);
        ++k.alloc_count;
        return Error{};
    }
    Error give_back(Live& b) override { classes_[b.slot].slots.give_back(b.address); return Error{}; }
    Error release_unused() override {
        for (auto& k : classes_) shrank(k.slots.release_unused());
        return Error{};
    }
    void release_all() noexcept override { for (auto& k : classes_) k.slots.clear(); }
    void details(AllocatorStatistics& s) const override { s.reuse.same_size_reuse = s.reuse.reuse_count; }

private:
    struct Class {
        detail::SlotBlocks slots;
        std::uint64_t alloc_count = 0;
    };

    static std::vector<std::size_t> default_classes() {
        std::vector<std::size_t> c;
        for (std::size_t s = 16; s <= 1024 * 1024; s *= 2) c.push_back(s);
        c.push_back(4 * 1024 * 1024);
        return c;
    }

    std::vector<std::size_t> class_sizes_;
    std::vector<Class> classes_;
};

} // namespace allocator_lab
