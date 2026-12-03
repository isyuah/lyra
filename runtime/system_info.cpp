#include "managed.h"

#include <cerrno>
#include <cstdint>
#include <uv.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#include <unistd.h>
#endif

namespace {

struct MemoryInfo {
    int status{};
    uint64_t total{}, available{};
};

}

extern "C" int64_t lyraOsCpuCount() {
#ifdef _WIN32
    const auto count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return count ? static_cast<int64_t>(count) : uv_translate_sys_error(GetLastError());
#else
    errno = 0;
    const auto count = sysconf(_SC_NPROCESSORS_ONLN);
    return count > 0 ? count : uv_translate_sys_error(errno ? errno : EIO);
#endif
}

extern "C" const MemoryInfo* lyraOsMemoryInfo() {
    MemoryInfo sample;
#ifdef _WIN32
    MEMORYSTATUSEX state{.dwLength = sizeof(MEMORYSTATUSEX)};
    if (!GlobalMemoryStatusEx(&state)) sample.status = uv_translate_sys_error(GetLastError());
    else sample = {.total = state.ullTotalPhys, .available = state.ullAvailPhys};
#else
    {
        lyraRuntime::GcBlocking blocked;
        sample.total = uv_get_total_memory();
        sample.available = uv_get_free_memory();
    }
    if (!sample.total) sample.status = UV_EIO;
#endif
    auto* result = lyraGcAllocTyped<MemoryInfo>();
    *result = sample;
    return result;
}

extern "C" int64_t lyraOsMemoryStatus(const MemoryInfo* sample) { return sample->status; }
extern "C" uint64_t lyraOsMemoryTotal(const MemoryInfo* sample) { return sample->total; }
extern "C" uint64_t lyraOsMemoryAvailable(const MemoryInfo* sample) { return sample->available; }

extern "C" int64_t lyraOsUptimeMillis() {
#ifdef _WIN32
    return GetTickCount64();
#else
    timespec elapsed;
    if (clock_gettime(CLOCK_BOOTTIME, &elapsed) < 0) return uv_translate_sys_error(errno);
    return elapsed.tv_sec * int64_t{1000} + elapsed.tv_nsec / 1'000'000;
#endif
}
