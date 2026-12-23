#pragma once

// Allocator Lab 1.0.0
// Interprocess shared-memory allocator (real Windows file mapping).
//
// A single named mapping is shared by processes. Allocation is arena-like
// (monotonic bump) inside the shared region, so separate OS processes can
// allocate from the same backing. A published block slot lets a second process
// locate and verify a creator's allocation.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <atomic>
#include <cstdint>
#include <string>
#include <utility>

#include "allocator_lab/detail/region_allocator.hpp"

namespace allocator_lab {

class SharedAllocator : public detail::RegionAllocator {
public:
    /// Create makes a new object and refuses a name that is in use. Open attaches to an
    /// existing one, which has the size its creator gave it. Names are UTF-8.
    enum class Mode { Create, Open };

    SharedAllocator(std::string object_name, std::size_t total_bytes, Mode mode, std::uint64_t field_id = 0)
        : RegionAllocator(field_id, "shared", AllocatorKind::Shared, MemoryDomain::Shared), object_name_(std::move(object_name)) {
#if defined(_WIN32)
        open(total_bytes, mode);
#else
        (void)total_bytes; (void)mode;
        set_unavailable(make_error(ErrorCode::no_backend, "shared memory requires Windows on this build"));
#endif
    }

    const std::string& object_name() const { return object_name_; }

    /// Publish a live allocation so a second process can locate it.
    Error publish(AllocationId handle) {
        std::lock_guard lock(mutex_);
        auto it = live_.find(handle);
        if (it == live_.end()) return make_error(ErrorCode::invalid_handle, "publish of unknown handle");
        SharedHeader* h = header();
        // Readers wait for an offset: it is there only while the size belongs to it.
        std::atomic_ref(h->published_offset).store(0);
        std::atomic_ref(h->published_size).store(it->second.size);
        std::atomic_ref(h->published_offset).store(static_cast<std::uint64_t>(static_cast<char*>(it->second.address) - region_));
        return Error{};
    }

    /// 0 until something was published, and after shutdown().
    std::uint64_t published_offset() const { return read(&SharedHeader::published_offset); }
    std::uint64_t published_size() const { return read(&SharedHeader::published_size); }

private:
    static constexpr std::uint64_t kSharedMagic = 0x53484D454DULL;
    struct SharedHeader { std::uint64_t magic, published_offset, published_size, next; };

#if defined(_WIN32)
    void open(std::size_t total_bytes, Mode mode) {
        const std::wstring name = widen(object_name_);
        if (name.empty()) return fail(ErrorCode::invalid_argument, "the name of a shared object must be UTF-8 text");
        std::size_t total = 0;
        if (mode == Mode::Create) {
            total = whole_pages(total_bytes);
            if (total == 0) return fail(ErrorCode::invalid_config, "the shared region is larger than the lab allows");
            mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                          static_cast<DWORD>(static_cast<std::uint64_t>(total) >> 32), static_cast<DWORD>(total & 0xFFFFFFFFu), name.c_str());
            const DWORD e = GetLastError();
            if (!mapping_) return fail(ErrorCode::init_failed, "CreateFileMapping failed", e);
            // Somebody else's object: nothing in it may be touched.
            if (e == ERROR_ALREADY_EXISTS) return fail(ErrorCode::already_live, "a shared object with this name exists");
        } else {
            mapping_ = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
            if (!mapping_) return fail(ErrorCode::not_found, "OpenFileMapping failed (stale/missing object)", GetLastError());
        }
        region_ = map_view();
        if (!region_) return;
        SharedHeader* h = header();
        if (mode == Mode::Create) {
            // The magic comes last: whoever sees it sees a complete header.
            std::atomic_ref(h->next).store(sizeof(SharedHeader));
            std::atomic_ref(h->magic).store(kSharedMagic);
        } else {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(region_, &mbi, sizeof(mbi)) != 0) total = mbi.RegionSize;
            const bool ready = std::atomic_ref(h->magic).load() == kSharedMagic;
            const std::uint64_t next = std::atomic_ref(h->next).load();
            if (!ready || next < sizeof(SharedHeader) || next > total) return fail(ErrorCode::init_failed, "the shared object is not one of the lab, or not ready");
        }
        opened(region_, total, &h->next, sizeof(SharedHeader), "Windows file mapping; arena-like allocation, interprocess");
    }
#endif

    SharedHeader* header() const { return reinterpret_cast<SharedHeader*>(region_); }
    std::uint64_t read(std::uint64_t SharedHeader::* field) const {
        std::lock_guard lock(mutex_);
        return region_ ? std::atomic_ref(header()->*field).load() : 0;
    }

    std::string object_name_;
};

} // namespace allocator_lab
