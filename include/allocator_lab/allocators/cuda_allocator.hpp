#pragma once

// Allocator Lab 1.0.0
// CUDA direct allocator: cudaMalloc / cudaFree.
//
// This header compiles both with and without CUDA. When ALLOCATOR_LAB_HAS_CUDA
// is NOT defined the allocator registers but reports no_backend, so nothing is
// fabricated and the rest of the lab remains fully functional.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <cstdint>
#include <string>
#include <utility>

#include "allocator_lab/detail/cuda_memory.hpp"

namespace allocator_lab {

class CudaDirectAllocator : public detail::CudaMemory {
public:
    explicit CudaDirectAllocator(std::string name = "cuda_direct", std::uint64_t field_id = 0)
        : CudaMemory(field_id, std::move(name), AllocatorKind::CudaDirect, MemoryDomain::Device, 256, "cudaMalloc/cudaFree") {}
    ~CudaDirectAllocator() override { shutdown(); }

#ifdef ALLOCATOR_LAB_HAS_CUDA
protected:
    Error take(std::size_t size, Live& b) override { b.size = size; return result(cudaMalloc(&b.address, size)); }
    Error give_back(Live& b) override { return result(cudaFree(b.address)); }
    // Device memory is not host-addressable: it is filled on the device.
    Error fill(void* p, std::size_t n, std::uint8_t value) override { return result(cudaMemset(p, value, n)); }
#endif
};

} // namespace allocator_lab
