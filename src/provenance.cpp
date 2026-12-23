// Allocator Lab 1.0.0
// Provenance capture: real OS/CPU/RAM/CUDA queries.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "allocator_lab/provenance.hpp"

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#else
  #include <sys/utsname.h>
  #include <unistd.h>
#endif
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#ifdef ALLOCATOR_LAB_HAS_CUDA
  #include <cuda_runtime.h>
#endif

namespace allocator_lab {
namespace {

#if defined(_WIN32)
std::string ws_to_utf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], len, nullptr, nullptr);
    return out;
}

std::string os_version() {
    typedef LONG(WINAPI* RtlGetVersionT)(PRTL_OSVERSIONINFOW);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    RtlGetVersionT fn = ntdll ? reinterpret_cast<RtlGetVersionT>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"))) : nullptr;
    RTL_OSVERSIONINFOW oi{}; oi.dwOSVersionInfoSize = sizeof(oi);
    if (!fn || fn(&oi) != 0) return "Windows (unknown)";
    return "Windows " + std::to_string(oi.dwMajorVersion) + "." + std::to_string(oi.dwMinorVersion) + "." + std::to_string(oi.dwBuildNumber);
}

std::string cpu_model() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t buf[512] = {0}; DWORD sz = sizeof(buf);
        DWORD type = 0;
        if (RegQueryValueExW(key, L"ProcessorNameString", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS) {
            RegCloseKey(key);
            return ws_to_utf8(buf);
        }
        RegCloseKey(key);
    }
    return "unknown";
}

std::uint32_t physical_cores() {
    // All processor groups, not only the one this process runs in.
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    std::vector<char> buf(len);
    if (len == 0 || !GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) return 0;
    std::uint32_t count = 0;
    for (DWORD at = 0; at < len; at += reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + at)->Size) ++count;
    return count;
}
#endif

void fill_cuda(BuildProvenance& p, const std::string& backend) {
    if (backend.find("cuda") == std::string::npos && backend.find("pinned") == std::string::npos) return;
#ifdef ALLOCATOR_LAB_HAS_CUDA
    int count = 0;
    if (cudaGetDeviceCount(&count) == cudaSuccess && count > 0) {
        cudaDeviceProp prop{};
        if (cudaGetDeviceProperties(&prop, 0) == cudaSuccess) {
            p.accelerator_name = prop.name;
        }
        int driver = 0, runtime = 0;
        if (cudaDriverGetVersion(&driver) == cudaSuccess) p.cuda_driver_version = std::to_string(driver);
        if (cudaRuntimeGetVersion(&runtime) == cudaSuccess) p.cuda_runtime_version = std::to_string(runtime);
    }
#else
    p.backend = backend + " (no cuda build)";
#endif
}

} // namespace

BuildProvenance make_provenance(const std::string& build_config, const std::string& backend) {
    BuildProvenance p;
    p.backend = backend;
#ifdef ALLOCATOR_LAB_GIT_REVISION
    p.git_revision = ALLOCATOR_LAB_GIT_REVISION;
#endif
#if defined(_WIN32)
    p.os = os_version();
    p.cpu_model = cpu_model();
    SYSTEM_INFO si{}; GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
        case PROCESSOR_ARCHITECTURE_AMD64: p.architecture = "x86_64"; break;
        case PROCESSOR_ARCHITECTURE_ARM64: p.architecture = "arm64"; break;
        case PROCESSOR_ARCHITECTURE_INTEL: p.architecture = "x86"; break;
        default: p.architecture = "unknown"; break;
    }
    p.logical_cores = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    p.physical_cores = physical_cores();
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) p.system_ram_bytes = ms.ullTotalPhys;
#else
    utsname u{};
    if (uname(&u) == 0) { p.os = std::string(u.sysname) + " " + u.release; p.architecture = u.machine; }
    p.logical_cores = std::thread::hardware_concurrency();
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGE_SIZE);
    if (pages > 0 && page > 0) p.system_ram_bytes = static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page);
#endif
#ifdef ALLOCATOR_LAB_CMAKE_VERSION
    p.cmake_version = ALLOCATOR_LAB_CMAKE_VERSION;
#endif
#ifdef _MSC_VER
    p.compiler = "MSVC";
#ifdef _MSC_FULL_VER
    p.compiler_version = std::to_string(_MSC_FULL_VER);
#else
    p.compiler_version = std::to_string(_MSC_VER);
#endif
#elif defined(__clang__)
    p.compiler = "Clang"; p.compiler_version = __clang_version__;   // defines __GNUC__ too
#elif defined(__GNUC__)
    p.compiler = "GCC"; p.compiler_version = __VERSION__;
#endif
    p.build_config = build_config;
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#if defined(_WIN32)
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char iso[32];
    if (std::strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &utc) != 0) p.timestamp_iso = iso;
    p.epoch_seconds = static_cast<std::int64_t>(now);
    fill_cuda(p, backend);
    return p;
}

} // namespace allocator_lab
