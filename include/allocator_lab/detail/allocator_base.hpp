#pragma once

// Allocator Lab 1.0.0
// What every built-in strategy has in common.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>

#include "allocator_lab/allocator.hpp"
#include "allocator_lab/config.hpp"
#include "allocator_lab/detail/platform.hpp"

namespace allocator_lab::detail {

/// Request checks, the table of live allocations, the counters and the lock.
///
/// A strategy supplies the mechanism: take, give_back, release_all and, where it has
/// them, resize and release_unused. These run with the lock held. Its destructor calls
/// shutdown(), so owned backing never outlives the strategy.
class AllocatorBase : public AllocatorStrategy {
public:
    AllocatorBase(AllocatorId uid, std::string name, AllocatorKind kind)
        : id_(uid), name_(std::move(name)), kind_(kind), next_id_(first_handle()) {}

    AllocatorId id() const noexcept override { return id_; }
    void set_id(AllocatorId id) noexcept override { id_ = id; }
    const std::string& name() const noexcept override { return name_; }
    AllocatorKind kind() const noexcept override { return kind_; }
    const AllocatorCapabilities& capabilities() const noexcept override { return caps_; }

    /// Why the strategy cannot allocate at all, or no error when it can.
    const Error& unavailable() const noexcept { return unavailable_; }

    AllocationResult allocate(const AllocationRequest& req) override {
        std::lock_guard lock(mutex_);
        AllocationResult r;
        std::size_t align = 0;
        r.error = check(req, default_align_, align);
        if (r.error.ok()) r.error = allocate_locked(req, align, r);
        if (!r.error.ok()) ++failures_;
        return r;
    }

    Error free(AllocationHandle handle) override {
        std::lock_guard lock(mutex_);
        Error e = free_locked(handle);
        if (!e.ok()) ++failures_;
        return e;
    }

    AllocationResult reallocate(AllocationHandle handle, const AllocationRequest& req) override {
        std::lock_guard lock(mutex_);
        AllocationResult r;
        r.error = reallocate_locked(handle, req, r);
        if (!r.error.ok()) ++failures_;
        return r;
    }

    Error query(AllocationHandle handle, AllocationInfo& out) override {
        std::lock_guard lock(mutex_);
        auto it = live_.find(handle);
        if (it == live_.end()) return make_error(ErrorCode::invalid_handle, "query of unknown handle");
        const Live& b = it->second;
        out.id = handle; out.size = b.size; out.granted_size = b.size; out.alignment = b.alignment;
        // Host stands for the strategy's own domain; any other one was asked for and served.
        out.domain = b.domain != MemoryDomain::Host || caps_.domains.empty() ? b.domain : caps_.domains.front();
        out.address = b.address; out.live = true; out.tag = b.tag;
        return Error{};
    }

    Error trim() override {
        if (!caps_.supports_trim) return make_error(ErrorCode::not_supported, "trim not supported");
        std::lock_guard lock(mutex_);
        return release_unused();
    }

    Error reset() override {
        if (!caps_.supports_reset) return make_error(ErrorCode::not_supported, "reset not supported");
        shutdown();
        return Error{};
    }

    /// Everything goes: the live allocations and the backing. The totals stay.
    void shutdown() noexcept override {
        std::lock_guard lock(mutex_);
        release_all();
        live_.clear();
        live_bytes_ = 0; reserved_ = 0;
    }

    AllocatorStatistics statistics() const override {
        std::lock_guard lock(mutex_);
        AllocatorStatistics s;
        s.allocator_id = id_; s.name = name_;
        s.live.live_count = live_.size(); s.live.live_bytes = live_bytes_;
        s.live.peak_live_count = peak_live_; s.live.peak_live_bytes = peak_bytes_;
        s.live.reserved = s.live.committed = reserved_;
        s.live.peak_reserved = s.live.peak_committed = peak_reserved_;
        s.accounting.total_requested_bytes = requested_bytes_;
        s.accounting.total_granted_bytes = granted_bytes_;
        s.accounting.internal_waste = granted_bytes_ - requested_bytes_;
        s.accounting.alignment_waste = alignment_waste_;
        s.accounting.released_bytes = released_bytes_;
        if (reuse_observable_) {
            s.accounting.reused_bytes = s.reuse.reuse_bytes = reused_bytes_;
            s.accounting.fresh_bytes = granted_bytes_ - reused_bytes_;
            s.reuse.pool_hits = s.reuse.reuse_count = reused_;
            s.reuse.fresh_allocations = grants_ - reused_;
        }
        s.reuse.trim_recovery_bytes = released_bytes_;
        s.reuse.backing_retained_after_workload = reserved_;
        FragmentationMetrics& f = s.fragmentation;
        f.internal_observable = granted_bytes_ != requested_bytes_ || backing_observable_;
        f.external_observable = false;   // details() says otherwise where free spans are known
        f.backing_observable = backing_observable_;
        f.internal_fragmentation = granted_bytes_ ? 1.0 - static_cast<double>(requested_bytes_) / static_cast<double>(granted_bytes_) : 0.0;
        f.live_bytes = live_bytes_; f.reserved_bytes = f.committed_bytes = reserved_;
        s.growth_events = growth_events_;
        s.success_count = success_; s.failure_count = failures_;
        details(s);
        return s;
    }

protected:
    struct Live {
        void* address = nullptr;
        std::size_t size = 0;        // granted; what the caller may use
        std::size_t requested = 0;
        std::size_t alignment = 0;   // the requested one on entry to take, the effective one after it
        MemoryDomain domain = MemoryDomain::Host;
        AllocationFlags flags = AllocationFlags::None;
        std::uint32_t tag = 0;
        bool reused = false;         // backing that was handed out before
        std::size_t slot = 0;        // for the strategy
    };

    /// Find `size` bytes (never 0) aligned to b.alignment; sets address, size and reused.
    virtual Error take(std::size_t size, Live& b) = 0;
    virtual Error give_back(Live& b) = 0;
    /// Change the size of b in place or by moving it. On failure b is as it was.
    virtual Error resize(std::size_t size, std::size_t align, Live& b) {
        (void)size; (void)align; (void)b;
        return make_error(ErrorCode::not_supported, "reallocation not supported");
    }
    /// Return backing that holds no allocation; shrank() counts it.
    virtual Error release_unused() { return Error{}; }
    /// Return all backing. By default every live allocation is given back.
    virtual void release_all() noexcept { for (auto& kv : live_) (void)give_back(kv.second); }
    /// Set the bytes of an allocation. Strategies of memory the host cannot reach override it.
    virtual Error fill(void* p, std::size_t n, std::uint8_t value) { std::memset(p, value, n); return Error{}; }
    /// Add what only the strategy knows: free spans, splits, merges.
    virtual void details(AllocatorStatistics& s) const { (void)s; }

    void set_capabilities(AllocatorCapabilities c) { caps_ = std::move(c); }
    void set_unavailable(Error why) {
        caps_.supports_allocate = false;
        caps_.notes = why.message;
        unavailable_ = std::move(why);
    }

    /// The most the strategy may hold: the caller's bound inside the bound of the lab.
    void set_limit(std::uint64_t max_bytes) { limit_ = std::min(max_bytes, bounds_.max_total_reserved_bytes); }
    std::uint64_t room() const noexcept { return limit_ > reserved_ ? limit_ - reserved_ : 0; }
    void grew(std::uint64_t bytes) noexcept {
        reserved_ += bytes; ++growth_events_;
        peak_reserved_ = std::max(peak_reserved_, reserved_);
    }
    void shrank(std::uint64_t bytes) noexcept { reserved_ -= bytes; released_bytes_ += bytes; }
    std::uint64_t live_bytes() const noexcept { return live_bytes_; }

    static constexpr std::size_t align_up(std::size_t v, std::size_t pow2) noexcept { return (v + pow2 - 1) & ~(pow2 - 1); }
    static Error out_of_memory() { return make_error(ErrorCode::out_of_memory, "no backing memory available"); }
    static Error at_capacity() { return make_error(ErrorCode::capacity_exceeded, "configured capacity reached"); }

    /// The backing for `need` bytes: whole multiples of `unit`, or what the limit still allows.
    std::size_t backing_size(std::size_t need, std::size_t unit) const {
        const std::uint64_t whole = (static_cast<std::uint64_t>(need) + unit - 1) / unit * unit;
        return static_cast<std::size_t>(std::min<std::uint64_t>(whole, room() & ~std::uint64_t{15}));
    }

    AllocatorId id_ = 0;
    std::string name_;
    AllocatorKind kind_ = AllocatorKind::System;
    AllocatorCapabilities caps_;
    Error unavailable_;
    Bounds bounds_;
    std::size_t default_align_ = default_alignment;
    bool reuse_observable_ = true;     // the strategy knows which backing was used before
    bool backing_observable_ = true;   // the strategy knows how much memory it holds
    std::uint64_t alignment_waste_ = 0;

    mutable std::mutex mutex_;
    std::unordered_map<AllocationId, Live> live_;

private:
    // Handles of two strategies never meet, so a foreign handle is always refused.
    static AllocationId first_handle() noexcept {
        static std::atomic<std::uint64_t> instances{0};
        return (instances.fetch_add(1, std::memory_order_relaxed) & 0xFFFFFF) << 40;
    }

    Error check(const AllocationRequest& req, std::size_t natural, std::size_t& align) const {
        if (!caps_.supports_allocate) return unavailable_;
        // Host is the default and stands for the strategy's own domain. Any other domain is
        // a demand, and it is never served from somewhere else.
        if (req.domain != MemoryDomain::Host && std::find(caps_.domains.begin(), caps_.domains.end(), req.domain) == caps_.domains.end())
            return make_error(ErrorCode::not_supported, "the strategy does not serve this memory domain");
        if (req.size > caps_.max_allocation_size) return make_error(ErrorCode::size_too_large, "request exceeds the largest allocation size");
        align = req.alignment ? req.alignment : natural;
        if (!is_power_of_two(align)) return make_error(ErrorCode::invalid_alignment, "alignment must be a power of two");
        if (align > caps_.max_alignment) return make_error(ErrorCode::alignment_unsupported, "alignment exceeds what the strategy supports");
        return Error{};
    }

    Error within_bounds(std::uint64_t live_before, std::size_t size) const {
        if (live_before > bounds_.max_total_live_bytes || size > bounds_.max_total_live_bytes - live_before) return at_capacity();
        return Error{};
    }

    Error allocate_locked(const AllocationRequest& req, std::size_t align, AllocationResult& r) {
        if (live_.size() >= bounds_.max_live_allocation_count) return at_capacity();
        if (Error e = within_bounds(live_bytes_, req.size)) return e;
        // Recorded first: nothing is taken that could not be recorded.
        const AllocationId id = next_id_ + 1;
        auto it = live_.try_emplace(id).first;
        Live& b = it->second;
        b.requested = req.size; b.alignment = align; b.domain = req.domain; b.flags = req.flags; b.tag = req.tag;
        Error e;
        try { e = take(req.size ? req.size : 1, b); }
        catch (const std::bad_alloc&) { e = out_of_memory(); }
        if (e.ok()) {
            if (has(req.flags, AllocationFlags::ZeroFill)) e = fill(b.address, b.size, 0);
            else if (has(req.flags, AllocationFlags::PoisonAlloc)) e = fill(b.address, b.size, kPoisonAllocByte);
            if (!e.ok()) (void)give_back(b);
        }
        if (!e.ok()) { live_.erase(it); return e; }
        next_id_ = id;
        ++success_;
        granted(b);
        peak_live_ = std::max<std::uint64_t>(peak_live_, live_.size());
        r.id = id; r.address = b.address; r.size = b.size; r.alignment = b.alignment; r.reused_backing = b.reused;
        return e;
    }

    Error free_locked(AllocationHandle handle) {
        if (!caps_.supports_free) {
            return unavailable_.ok() ? make_error(ErrorCode::not_supported, "the strategy does not free single allocations") : unavailable_;
        }
        auto it = live_.find(handle);
        if (it == live_.end()) return make_error(ErrorCode::invalid_handle, "free of unknown/foreign handle");
        if (has(it->second.flags, AllocationFlags::PoisonFree)) (void)fill(it->second.address, it->second.size, kPoisonFreeByte);
        const std::size_t size = it->second.size;
        Error e;
        try { e = give_back(it->second); }
        catch (const std::bad_alloc&) { e = out_of_memory(); }
        if (!e.ok()) return e;
        live_.erase(it);
        live_bytes_ -= size;
        ++success_;
        return e;
    }

    Error reallocate_locked(AllocationHandle handle, const AllocationRequest& req, AllocationResult& r) {
        if (!caps_.supports_reallocate) return unavailable_.ok() ? make_error(ErrorCode::not_supported, "reallocation not supported") : unavailable_;
        auto it = live_.find(handle);
        if (it == live_.end()) return make_error(ErrorCode::invalid_handle, "realloc of unknown handle");
        Live& b = it->second;
        std::size_t align = 0;
        if (Error e = check(req, b.alignment, align)) return e;
        const std::size_t before = b.size;
        if (Error e = within_bounds(live_bytes_ - before, req.size)) return e;
        if (Error e = resize(req.size ? req.size : 1, align, b)) return e;
        live_bytes_ -= before;
        b.requested = req.size; b.tag = req.tag; b.reused = false;
        if (b.size > before) {
            std::uint8_t* grown = static_cast<std::uint8_t*>(b.address) + before;
            if (has(req.flags, AllocationFlags::ZeroFill)) (void)fill(grown, b.size - before, 0);
            else if (has(req.flags, AllocationFlags::PoisonAlloc)) (void)fill(grown, b.size - before, kPoisonAllocByte);
        }
        ++success_;
        granted(b);
        r.id = handle; r.address = b.address; r.size = b.size; r.alignment = b.alignment;
        return Error{};
    }

    void granted(const Live& b) noexcept {
        ++grants_;
        requested_bytes_ += b.requested; granted_bytes_ += b.size; live_bytes_ += b.size;
        if (b.reused) { ++reused_; reused_bytes_ += b.size; }
        peak_bytes_ = std::max(peak_bytes_, live_bytes_);
    }

    AllocationId next_id_;
    std::uint64_t limit_ = bounds_.max_total_reserved_bytes;
    std::uint64_t reserved_ = 0, peak_reserved_ = 0, growth_events_ = 0, released_bytes_ = 0;
    std::uint64_t live_bytes_ = 0, peak_live_ = 0, peak_bytes_ = 0;
    std::uint64_t requested_bytes_ = 0, granted_bytes_ = 0, reused_bytes_ = 0;
    std::uint64_t grants_ = 0, reused_ = 0, success_ = 0, failures_ = 0;
};

} // namespace allocator_lab::detail
