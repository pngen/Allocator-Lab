// Allocator Lab 1.0.0
// Device / backend property implementation.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "allocator_lab/backend.hpp"

#ifdef ALLOCATOR_LAB_HAS_CUDA
  #include <cuda_runtime.h>
#endif

namespace allocator_lab {

DeviceInfo query_device_info(const std::string& backend) {
    DeviceInfo info;
    info.backend = backend;
    info.has_cuda_build = false;
#ifdef ALLOCATOR_LAB_HAS_CUDA
    info.has_cuda_build = true;
    if (backend != "cuda" && backend != "pinned") return info;   // no other backend is known
    int count = 0;
    if (cudaGetDeviceCount(&count) == cudaSuccess) {
        info.device_count = count;
        info.available = count > 0;
        if (count > 0) {
            cudaDeviceProp prop{};
            if (cudaGetDeviceProperties(&prop, 0) == cudaSuccess) {
                info.name = prop.name;
                info.total_memory_bytes = static_cast<std::uint64_t>(prop.totalGlobalMem);
            }
            std::size_t free = 0, total = 0;
            if (cudaMemGetInfo(&free, &total) == cudaSuccess) {
                info.free_memory_bytes = static_cast<std::uint64_t>(free);
                if (info.total_memory_bytes == 0) info.total_memory_bytes = static_cast<std::uint64_t>(total);
            }
            int driver = 0, runtime = 0;
            if (cudaDriverGetVersion(&driver) == cudaSuccess) info.driver_version = std::to_string(driver);
            if (cudaRuntimeGetVersion(&runtime) == cudaSuccess) info.runtime_version = std::to_string(runtime);
            // The device has to support memory pools; a new enough runtime alone does not do.
            int pools = 0;
            info.supports_cuda_malloc_async = cudaDeviceGetAttribute(&pools, cudaDevAttrMemoryPoolsSupported, 0) == cudaSuccess && pools != 0;
        }
    }
#else
    info.available = false;
#endif
    return info;
}

std::vector<BackendProbe> probe_backends() {
    std::vector<BackendProbe> out;
    out.push_back({ "host", true, "system malloc/free" });
    out.push_back({ "aligned", true, "aligned system allocation" });
    const DeviceInfo d = query_device_info("cuda");
    const std::string missing = d.has_cuda_build ? "no CUDA device" : "built without CUDA";
    out.push_back({ "pinned", d.available, d.available ? "cudaMallocHost on " + d.name : missing });
    out.push_back({ "cuda", d.available, d.available ? "cudaMalloc on " + d.name : missing });
    out.push_back({ "cuda_pool", d.supports_cuda_malloc_async, !d.available ? missing : d.supports_cuda_malloc_async ? "cudaMallocAsync on " + d.name : "the device has no memory pools" });
#if defined(_WIN32)
    out.push_back({ "shared", true, "Windows file mapping available" });
    out.push_back({ "mapped", true, "file-backed mapping available" });
#else
    out.push_back({ "shared", false, "requires Windows" });
    out.push_back({ "mapped", false, "requires Windows" });
#endif
    return out;
}

} // namespace allocator_lab
