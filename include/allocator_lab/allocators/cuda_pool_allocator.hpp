#pragma once

// Allocator Lab 1.0.0
// CUDA pool / async allocator: cudaMallocAsync / cudaFreeAsync.
//
// Completed-work semantics: allocation is enqueued on a stream. The runner calls
// sync() before it reads the clock, so throughput represents completed work.
// The latency of one call is the time to submit it.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <cstdint>
#include <string>
#include <utility>

#include "allocator_lab/detail/cuda_memory.hpp"

namespace allocator_lab {

class CudaPoolAllocator : public detail::CudaMemory {
public:
    explicit CudaPoolAllocator(std::string name = "cuda_pool", std::uint64_t field_id = 0)
        : CudaMemory(field_id, std::move(name), AllocatorKind::CudaPool, MemoryDomain::Device, 256,
                     "cudaMallocAsync/cudaFreeAsync on the pool of the device; completed work must be synchronized") {
#ifdef ALLOCATOR_LAB_HAS_CUDA
        AllocatorCapabilities c = capabilities();
        c.supports_trim = true;
        c.is_experimental = true;
        set_capabilities(std::move(c));
#endif
    }
    ~CudaPoolAllocator() override { shutdown(); }

#ifdef ALLOCATOR_LAB_HAS_CUDA
    /// Wait until every allocation and free so far has taken place on the device.
    Error sync() override { return result(cudaStreamSynchronize(stream_)); }

protected:
    Error take(std::size_t size, Live& b) override { b.size = size; return result(cudaMallocAsync(&b.address, size, stream_)); }
    Error give_back(Live& b) override { return result(cudaFreeAsync(b.address, stream_)); }
    Error fill(void* p, std::size_t n, std::uint8_t value) override { return result(cudaMemsetAsync(p, value, n, stream_)); }

    /// The pool of the device gives back the memory that nothing uses.
    Error release_unused() override {
        if (Error e = sync()) return e;   // a free counts once it has taken place
        int device = 0;
        cudaMemPool_t pool = nullptr;
        if (Error e = result(cudaGetDevice(&device))) return e;
        if (Error e = result(cudaDeviceGetMemPool(&pool, device))) return e;
        return result(cudaMemPoolTrimTo(pool, 0));
    }

    void release_all() noexcept override {
        CudaMemory::release_all();
        if (!live_.empty()) (void)cudaStreamSynchronize(stream_);
    }

private:
    cudaStream_t stream_ = nullptr;
#endif
};

} // namespace allocator_lab
