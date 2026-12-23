#pragma once

// Allocator Lab 1.0.0
// File-backed / memory-mapped allocator (real Windows file mapping).
//
// Arena-like bump allocation inside a memory-mapped file. Setup (create/map)
// latency is recorded separately from allocation cost so the two can be
// reported independently.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>

#include "allocator_lab/detail/region_allocator.hpp"

namespace allocator_lab {

class MappedAllocator : public detail::RegionAllocator {
public:
    /// With `create` the file is made, or emptied when it exists, and gets `total_bytes`.
    /// Without it an existing file of the lab is opened with the size it has, and
    /// allocation goes on after what it holds. The path is UTF-8.
    MappedAllocator(std::string path, std::size_t total_bytes, bool create, std::uint64_t field_id = 0)
        : RegionAllocator(field_id, "mapped", AllocatorKind::Mapped, MemoryDomain::Mapped), path_(std::move(path)) {
#if defined(_WIN32)
        const auto t0 = std::chrono::steady_clock::now();
        open(total_bytes, create);
        setup_latency_ns_ = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
#else
        (void)total_bytes; (void)create;
        set_unavailable(make_error(ErrorCode::no_backend, "mapped memory requires Windows on this build"));
#endif
    }

    const std::string& path() const { return path_; }
    std::uint64_t setup_latency_ns() const { return setup_latency_ns_; }

private:
    static constexpr std::uint64_t kMappedMagic = 0x4D4150504DULL;
    struct MappedHeader { std::uint64_t magic, next; };

#if defined(_WIN32)
    void open(std::size_t total_bytes, bool create) {
        const std::wstring path = widen(path_);
        if (path.empty()) return fail(ErrorCode::invalid_argument, "the path must be UTF-8 text");
        std::size_t total = create ? whole_pages(total_bytes) : 0;
        if (create && total == 0) return fail(ErrorCode::invalid_config, "the mapped region is larger than the lab allows");
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     create ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const DWORD e = GetLastError();
        if (f == INVALID_HANDLE_VALUE) return fail(ErrorCode::init_failed, "cannot open the file", e);
        file_ = f;
        LARGE_INTEGER size{};
        if (create) {
            size.QuadPart = static_cast<LONGLONG>(total);
            if (!SetFilePointerEx(file_, size, nullptr, FILE_BEGIN) || !SetEndOfFile(file_)) {
                const DWORD why = GetLastError();
                fail(ErrorCode::init_failed, "cannot give the file its size", why);
                if (e != ERROR_ALREADY_EXISTS) DeleteFileW(path.c_str());
                return;
            }
        } else {
            if (!GetFileSizeEx(file_, &size)) return fail(ErrorCode::init_failed, "cannot read the size of the file", GetLastError());
            // An empty or tiny file cannot be mapped and is none of the lab's.
            if (size.QuadPart < 4096) return fail(ErrorCode::init_failed, "the file is not a mapped region of the lab");
            total = static_cast<std::size_t>(size.QuadPart);
        }
        // Without a name: two files never share a mapping, and views of one file agree.
        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READWRITE, 0, 0, nullptr);
        if (!mapping_) return fail(ErrorCode::init_failed, "CreateFileMapping failed", GetLastError());
        region_ = map_view();
        if (!region_) return;
        MappedHeader* h = reinterpret_cast<MappedHeader*>(region_);
        if (create) {
            std::atomic_ref(h->next).store(sizeof(MappedHeader));
            std::atomic_ref(h->magic).store(kMappedMagic);
        } else {
            const bool ours = std::atomic_ref(h->magic).load() == kMappedMagic;
            const std::uint64_t next = std::atomic_ref(h->next).load();
            if (!ours || next < sizeof(MappedHeader) || next > total) return fail(ErrorCode::init_failed, "the file is not a mapped region of the lab");
        }
        opened(region_, total, &h->next, sizeof(MappedHeader), "file-backed mapping; arena-like allocation");
    }
#endif

    std::string path_;
    std::uint64_t setup_latency_ns_ = 0;
};

} // namespace allocator_lab
