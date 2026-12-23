#pragma once

// Allocator Lab 1.0.0
// What the strategies over CUDA memory have in common.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <string>
#include <utility>

#include "allocator_lab/detail/allocator_base.hpp"

#ifdef ALLOCATOR_LAB_HAS_CUDA
  #include <cuda_runtime.h>
#endif

namespace allocator_lab::detail {

/// Every allocation is one block of the CUDA runtime, aligned to 256 bytes. Without CUDA
/// the strategy exists and answers no_backend; nothing is fabricated.
class CudaMemory : public AllocatorBase {
protected:
    CudaMemory(AllocatorId uid, std::string name, AllocatorKind kind, MemoryDomain domain, std::size_t max_alignment, std::string notes)
        : AllocatorBase(uid, std::move(name), kind) {
        reuse_observable_ = backing_observable_ = false;
        default_align_ = 256;
        AllocatorCapabilities c;
        c.supports_alignment = true;
        c.is_thread_safe = true;
        c.max_alignment = max_alignment;
        c.max_allocation_size = bounds_.max_allocation_size;
        c.domains = { domain };
        c.notes = std::move(notes);
        set_capabilities(std::move(c));
#ifndef ALLOCATOR_LAB_HAS_CUDA
        set_unavailable(make_error(ErrorCode::no_backend, "CUDA is not available in this build"));
#endif
    }

#ifdef ALLOCATOR_LAB_HAS_CUDA
    static Error result(cudaError_t e) {
        if (e == cudaSuccess) return Error{};
        ErrorCode code = ErrorCode::operation_failed;
        switch (e) {
            case cudaErrorMemoryAllocation: code = ErrorCode::out_of_memory; break;
            case cudaErrorInvalidValue: code = ErrorCode::invalid_argument; break;
            case cudaErrorInvalidDevicePointer: code = ErrorCode::invalid_handle; break;
            case cudaErrorNotSupported: code = ErrorCode::not_supported; break;
            case cudaErrorNoDevice: case cudaErrorInsufficientDriver: case cudaErrorInitializationError: code = ErrorCode::no_backend; break;
            default: break;
        }
        return make_error(code, cudaGetErrorName(e));
    }
#else
    Error take(std::size_t, Live&) override { return unavailable(); }
    Error give_back(Live&) override { return unavailable(); }
#endif
};

} // namespace allocator_lab::detail
