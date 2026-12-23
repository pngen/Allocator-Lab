#pragma once

// Allocator Lab 1.0.0
// Pinned (page-locked) host allocator: cudaMallocHost / cudaFreeHost.
//
// Pinned memory is a constrained system resource; keep allocations bounded.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>

#include "allocator_lab/detail/cuda_memory.hpp"

namespace allocator_lab {

class PinnedAllocator : public detail::CudaMemory {
public:
    explicit PinnedAllocator(std::uint64_t budget_bytes = 256ull * 1024 * 1024, std::string name = "pinned", std::uint64_t field_id = 0)
        : CudaMemory(field_id, std::move(name), AllocatorKind::Pinned, MemoryDomain::Pinned, 4096, "cudaMallocHost/cudaFreeHost (page-locked)"),
          budget_bytes_(budget_bytes) {
        AllocatorCapabilities c = capabilities();
        c.max_allocation_size = static_cast<std::size_t>(std::min(budget_bytes, bounds_.max_allocation_size));
        set_capabilities(std::move(c));
    }
    ~PinnedAllocator() override { shutdown(); }

    std::uint64_t budget_bytes() const { return budget_bytes_; }

#ifdef ALLOCATOR_LAB_HAS_CUDA
protected:
    Error take(std::size_t size, Live& b) override {
        if (size > budget_bytes_ - live_bytes()) return make_error(ErrorCode::capacity_exceeded, "pinned budget reached");
        if (Error e = result(cudaMallocHost(&b.address, size))) return e;
        // The runtime promises no alignment; an address that does not have the one asked
        // for is not handed out.
        if (reinterpret_cast<std::uintptr_t>(b.address) % b.alignment != 0) {
            (void)cudaFreeHost(b.address);
            return make_error(ErrorCode::alignment_unsupported, "the pinned block is not aligned as requested");
        }
        b.size = size;
        return Error{};
    }
    Error give_back(Live& b) override { return result(cudaFreeHost(b.address)); }
#endif

private:
    std::uint64_t budget_bytes_ = 0;
};

} // namespace allocator_lab
