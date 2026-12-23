#pragma once

// Allocator Lab 1.0.0
// What the shared and the mapped strategy have in common: a Windows file mapping
// and arena-like allocation inside it.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>

#include "allocator_lab/detail/allocator_base.hpp"

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#endif

namespace allocator_lab::detail {

/// Bump allocation inside a view of a file mapping. The position lives in the region and
/// moves by compare-and-exchange, so other processes may allocate from it at the same time.
class RegionAllocator : public AllocatorBase {
public:
    ~RegionAllocator() override { shutdown(); }

    char* region() const { std::lock_guard lock(mutex_); return region_; }
    std::size_t region_size() const { std::lock_guard lock(mutex_); return total_; }
    /// The region is mapped: set up without an error and not shut down.
    bool initialized() const { std::lock_guard lock(mutex_); return region_ != nullptr; }

protected:
    RegionAllocator(AllocatorId uid, std::string name, AllocatorKind kind, MemoryDomain domain)
        : AllocatorBase(uid, std::move(name), kind) {
        reuse_observable_ = false;
        default_align_ = 16;
        AllocatorCapabilities c;
        // Arena-like: free() always answers not_supported, and says so here too.
        c.supports_free = c.allows_per_object_free = false;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.max_alignment = 4096;
        c.domains = { domain };
        set_capabilities(std::move(c));
    }

    /// The region is ready. Allocation starts at `header`; `next` lies inside the header.
    void opened(char* region, std::size_t total, std::uint64_t* next, std::size_t header, std::string notes) {
        region_ = region; total_ = total; next_ = next;
        AllocatorCapabilities c = capabilities();
        c.max_allocation_size = static_cast<std::size_t>(std::min<std::uint64_t>(total - header, bounds_.max_allocation_size));
        c.notes = std::move(notes);
        set_capabilities(std::move(c));
        grew(total);
    }

    Error take(std::size_t size, Live& b) override {
        if (!region_) return make_error(ErrorCode::init_failed, "the region was shut down");
        std::atomic_ref<std::uint64_t> next(*next_);
        for (std::uint64_t cur = next.load();;) {
            // The address is aligned, not only the size: the block starts at the next
            // multiple of the alignment (the view itself is page-aligned).
            if (cur > total_) return at_capacity();
            const std::uint64_t start = align_up(static_cast<std::size_t>(cur), b.alignment);
            if (start > total_ || size > total_ - start) return at_capacity();
            const std::uint64_t end = std::min<std::uint64_t>(start + align_up(size, 16), total_);
            if (!next.compare_exchange_weak(cur, end)) continue;
            alignment_waste_ += start - cur;
            b.address = region_ + start; b.size = size;
            return Error{};
        }
    }
    Error give_back(Live&) override { return Error{}; }

    void release_all() noexcept override {
#if defined(_WIN32)
        if (region_) UnmapViewOfFile(region_);
        if (mapping_) CloseHandle(mapping_);
        if (file_) CloseHandle(file_);
        mapping_ = file_ = nullptr;
#endif
        region_ = nullptr; next_ = nullptr; total_ = 0;
    }

#if defined(_WIN32)
    /// UTF-8 to UTF-16; empty when the text is empty, not UTF-8 or contains a zero.
    static std::wstring widen(const std::string& s) {
        if (s.empty() || s.size() > 32767 || s.find('\0') != std::string::npos) return {};
        const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(static_cast<std::size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
        return w;
    }
    /// The size of a new region: whole pages, a header and at least one page.
    std::size_t whole_pages(std::size_t bytes) const {
        const std::uint64_t wanted = std::max<std::uint64_t>(bytes, 2 * 4096);
        return wanted > bounds_.max_total_reserved_bytes ? 0 : align_up(static_cast<std::size_t>(wanted), 4096);
    }
    /// Give up: close what is open and say why.
    void fail(ErrorCode code, const std::string& what, DWORD system_error = 0) {
        release_all();
        set_unavailable(make_error(code, system_error ? what + " (Windows error " + std::to_string(system_error) + ")" : what));
    }
    /// Map the whole of mapping_; null and an error when that fails.
    char* map_view() {
        void* view = MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, 0);
        if (!view) fail(ErrorCode::init_failed, "MapViewOfFile failed", GetLastError());
        return static_cast<char*>(view);
    }

    HANDLE file_ = nullptr, mapping_ = nullptr;
#endif

    char* region_ = nullptr;

private:
    std::size_t total_ = 0;
    std::uint64_t* next_ = nullptr;
};

} // namespace allocator_lab::detail
