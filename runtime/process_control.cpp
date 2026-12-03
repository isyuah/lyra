#include "fs_native.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <climits>
#include <limits>
#include <span>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sched.h>
#endif

namespace {

using namespace lyraRuntime::fs;

int controlStatus(int status) {
    if (status == UV_EINVAL) return fileInvalid;
    if (status == UV_ESRCH) return fileNotFound;
    return metadataStatus(status);
}

bool validPid(int64_t pid) { return pid > 0 && pid <= std::numeric_limits<uv_pid_t>::max(); }

#ifdef _WIN32
using MaskWord = DWORD_PTR;

struct Process {
    HANDLE handle{};
    ~Process() { if (handle) CloseHandle(handle); }

    int open(uv_pid_t pid, bool writing) {
        handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | (writing ? PROCESS_SET_INFORMATION : 0), FALSE, pid);
        if (handle) return 0;
        const auto error = GetLastError();
        return error == ERROR_INVALID_PARAMETER ? UV_ESRCH : uv_translate_sys_error(error);
    }

    int affinity(std::vector<MaskWord>& words) const {
        USHORT count = GetActiveProcessorGroupCount();
        std::vector<USHORT> groups(count);
        if (!GetProcessGroupAffinity(handle, &count, groups.data())) return uv_translate_sys_error(GetLastError());
        if (count != 1) return UV_ENOTSUP;
        MaskWord process, system;
        if (!GetProcessAffinityMask(handle, &process, &system)) return uv_translate_sys_error(GetLastError());
        if (!process) return UV_ENOTSUP;
        words.resize(static_cast<size_t>(groups[0]) + 1);
        words.back() = process;
        return 0;
    }

    int setAffinity(std::span<const MaskWord> words) const {
        if (!words.back()) return UV_EINVAL;
        for (const auto word : words.first(words.size() - 1)) if (word) return UV_ENOTSUP;
        return SetProcessAffinityMask(handle, words.back()) ? 0 : uv_translate_sys_error(GetLastError());
    }
};
#else
using MaskWord = unsigned long;

struct Process {
    uv_pid_t pid{};
    int open(uv_pid_t pid, bool) { this->pid = pid; return 0; }

    int affinity(std::vector<MaskWord>& words) const {
        words.resize(sizeof(cpu_set_t) / sizeof(MaskWord));
        while (sched_getaffinity(pid, words.size() * sizeof(MaskWord), reinterpret_cast<cpu_set_t*>(words.data())) != 0) {
            if (errno != EINVAL) return uv_translate_sys_error(errno);
            if (words.size() > static_cast<size_t>(INT_MAX) / (2 * sizeof(MaskWord))) return UV_E2BIG;
            words.resize(words.size() * 2);
        }
        return 0;
    }

    int setAffinity(std::span<const MaskWord> words) const {
        return sched_setaffinity(pid, words.size_bytes(), reinterpret_cast<const cpu_set_t*>(words.data())) == 0
            ? 0 : uv_translate_sys_error(errno);
    }
};
#endif

constexpr auto wordBits = std::numeric_limits<MaskWord>::digits;

struct Priority { int status, value; };

struct Affinity {
    int status;
    int64_t count;
    const int64_t* cpus() const { return reinterpret_cast<const int64_t*>(this + 1); }
};

const Affinity* affinityResult(int status, std::span<const int64_t> cpus = {}) {
    auto* result = static_cast<Affinity*>(lyraGcAllocAtomic(sizeof(Affinity) + cpus.size_bytes()));
    *result = {controlStatus(status), static_cast<int64_t>(cpus.size())};
    std::ranges::copy(cpus, reinterpret_cast<int64_t*>(result + 1));
    return result;
}

}

extern "C" const Priority* lyraOsProcessPriority(int64_t pid) {
    int priority{};
    const auto status = validPid(pid) ? uv_os_getpriority(static_cast<uv_pid_t>(pid), &priority) : UV_EINVAL;
    auto* result = lyraGcAllocTyped<Priority>();
    *result = {controlStatus(status), priority};
    return result;
}

extern "C" int64_t lyraOsPriorityStatus(const Priority* sample) { return sample->status; }
extern "C" int64_t lyraOsPriorityValue(const Priority* sample) { return sample->value; }

extern "C" int64_t lyraOsSetProcessPriority(int64_t pid, int64_t priority) {
    if (!validPid(pid) || priority < -20 || priority > 19) return fileInvalid;
    return controlStatus(uv_os_setpriority(static_cast<uv_pid_t>(pid), static_cast<int>(priority)));
}

extern "C" const Affinity* lyraOsProcessAffinity(int64_t pid) {
    if (!validPid(pid)) return affinityResult(UV_EINVAL);
    Process process;
    if (auto status = process.open(static_cast<uv_pid_t>(pid), false)) return affinityResult(status);
    std::vector<MaskWord> words;
    if (auto status = process.affinity(words)) return affinityResult(status);
    std::vector<int64_t> cpus;
    for (size_t index = 0; index < words.size(); ++index)
        for (auto word = words[index]; word; word &= word - 1)
            cpus.push_back(static_cast<int64_t>(index) * wordBits + std::countr_zero(word));
    return affinityResult(0, cpus);
}

extern "C" int64_t lyraOsAffinityStatus(const Affinity* sample) { return sample->status; }
extern "C" int64_t lyraOsAffinityCount(const Affinity* sample) { return sample->count; }
extern "C" int64_t lyraOsAffinityAt(const Affinity* sample, int64_t index) { return sample->cpus()[index]; }

extern "C" int64_t* lyraOsAffinityInput(int64_t count) {
    return static_cast<int64_t*>(lyraGcAllocAtomic(static_cast<size_t>(count) * sizeof(int64_t)));
}

extern "C" void lyraOsAffinityInputSet(int64_t* data, int64_t index, int64_t cpu) { data[index] = cpu; }

extern "C" int64_t lyraOsSetProcessAffinity(int64_t pid, const int64_t* cpus, int64_t count) {
    if (!validPid(pid) || count == 0) return fileInvalid;
    Process process;
    if (auto status = process.open(static_cast<uv_pid_t>(pid), true)) return controlStatus(status);
    std::vector<MaskWord> words;
    if (auto status = process.affinity(words)) return controlStatus(status);
    std::ranges::fill(words, 0);
    for (const auto cpu : std::span(cpus, static_cast<size_t>(count))) {
        if (cpu < 0 || static_cast<uint64_t>(cpu) / wordBits >= words.size()) return fileInvalid;
        words[cpu / wordBits] |= MaskWord{1} << (cpu % wordBits);
    }
    return controlStatus(process.setAffinity(words));
}
