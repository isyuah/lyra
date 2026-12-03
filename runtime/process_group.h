#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <uv.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace lyraRuntime {
namespace processGroup {

inline void closeFile(uv_file file) {
#ifdef _WIN32
    _close(file);
#else
    ::close(file);
#endif
}

struct PipeFiles {
    std::array<uv_file, 3> child{-1, -1, -1};

    ~PipeFiles() { for (auto file : child) if (file >= 0) closeFile(file); }

    template<std::size_t Count>
    int open(const std::array<uv_pipe_t*, Count>& streams) {
        for (unsigned index = 0; index < streams.size(); ++index) {
            uv_file ends[2];
            const unsigned parentSide = index == 0 ? 1 : 0;
            int status = uv_pipe(ends, parentSide == 0 ? UV_NONBLOCK_PIPE : 0, parentSide == 1 ? UV_NONBLOCK_PIPE : 0);
            if (status) return status;
            child[index] = ends[1 - parentSide];
#ifndef _WIN32
            if (child[index] < 3) {
                auto replacement = fcntl(child[index], F_DUPFD_CLOEXEC, 3);
                if (replacement < 0) { closeFile(ends[parentSide]); return uv_translate_sys_error(errno); }
                closeFile(child[index]);
                child[index] = replacement;
            }
#endif
            status = uv_pipe_open(streams[index], ends[parentSide]);
            if (status) { closeFile(ends[parentSide]); return status; }
        }
        return 0;
    }
};

#ifdef _WIN32
struct Handle {
    HANDLE value{};
    ~Handle() { if (value) CloseHandle(value); }
    HANDLE release() { return std::exchange(value, nullptr); }
};

struct LaunchAttribute {
    std::vector<std::byte> storage;
    PPROC_THREAD_ATTRIBUTE_LIST value{};

    ~LaunchAttribute() { if (value) DeleteProcThreadAttributeList(value); }

    int set(DWORD_PTR attribute, void* data, std::size_t size) {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        storage.resize(bytes);
        auto* list = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes)) return uv_translate_sys_error(GetLastError());
        value = list;
        if (!UpdateProcThreadAttribute(value, 0, attribute, data, size, nullptr, nullptr)) return uv_translate_sys_error(GetLastError());
        return 0;
    }
};

inline std::wstring wide(std::string_view text) {
    auto size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring value(size, L'\0');
    if (size) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), value.data(), size);
    return value;
}

inline int compareName(std::wstring_view first, std::wstring_view second) {
    return CompareStringOrdinal(first.data(), static_cast<int>(first.size()), second.data(), static_cast<int>(second.size()), TRUE);
}

inline std::wstring environmentValue(const wchar_t* name) {
    auto size = GetEnvironmentVariableW(name, nullptr, 0);
    while (size) {
        std::wstring value(size, L'\0');
        auto count = GetEnvironmentVariableW(name, value.data(), size);
        if (count < size) { value.resize(count); return value; }
        size = count;
    }
    return {};
}

inline std::wstring environmentBlock(char* const* env, std::wstring& path) {
    if (!env) { path = environmentValue(L"PATH"); return {}; }
    std::vector<std::wstring> entries;
    for (auto current = env; *current; ++current) entries.push_back(wide(*current));
    auto key = [](std::wstring_view entry) { return entry.substr(0, entry.find(L'=', 1)); };
    auto entryFor = [&](std::wstring_view name) {
        return std::find_if(entries.begin(), entries.end(), [&](const auto& entry) { return compareName(key(entry), name) == CSTR_EQUAL; });
    };
    for (auto name : {L"HOMEDRIVE", L"HOMEPATH", L"LOGONSERVER", L"PATH", L"SYSTEMDRIVE", L"SYSTEMROOT",
                      L"TEMP", L"USERDOMAIN", L"USERNAME", L"USERPROFILE", L"WINDIR"}) {
        if (entryFor(name) == entries.end()) {
            auto value = environmentValue(name);
            if (!value.empty()) entries.emplace_back(std::wstring(name) + L"=" + value);
        }
    }
    if (auto found = entryFor(L"PATH"); found != entries.end()) path = found->substr(found->find(L'=') + 1);
    std::sort(entries.begin(), entries.end(), [&](const auto& first, const auto& second) { return compareName(key(first), key(second)) == CSTR_LESS_THAN; });
    std::wstring block;
    for (const auto& entry : entries) { block += entry; block += L'\0'; }
    if (block.empty()) block += L'\0';
    block += L'\0';
    return block;
}

inline void quote(std::wstring& command, std::wstring_view argument) {
    if (!command.empty()) command += L' ';
    command += L'"';
    std::size_t slashes = 0;
    for (auto character : argument) {
        if (character == L'\\') { ++slashes; continue; }
        command.append(character == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        command += character;
        slashes = 0;
    }
    command.append(slashes * 2, L'\\');
    command += L'"';
}

inline std::wstring executable(std::wstring name, const std::wstring& cwd, std::wstring path) {
    if (!cwd.empty() && (name.find_first_of(L"/\\") != name.npos) && name[0] != L'/' && name[0] != L'\\' &&
        (name.size() < 2 || name[1] != L':')) name = cwd + L"\\" + name;
    if (!cwd.empty()) path = cwd + L";" + path;
    else path = L".;" + path;
    auto size = SearchPathW(path.c_str(), name.c_str(), L".exe", 0, nullptr, nullptr);
    if (!size) return {};
    std::wstring result(size, L'\0');
    auto count = SearchPathW(path.c_str(), name.c_str(), L".exe", size, result.data(), nullptr);
    if (!count || count >= size) return {};
    result.resize(count);
    return result;
}
#else

struct SpawnSetup {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    bool actionsReady{}, attributesReady{};

    ~SpawnSetup() {
        if (attributesReady) posix_spawnattr_destroy(&attributes);
        if (actionsReady) posix_spawn_file_actions_destroy(&actions);
    }

    int prepare(const std::string& cwd, short flags) {
        if (auto status = posix_spawn_file_actions_init(&actions)) return uv_translate_sys_error(status);
        actionsReady = true;
        if (auto status = posix_spawnattr_init(&attributes)) return uv_translate_sys_error(status);
        attributesReady = true;
        if (!cwd.empty()) if (auto status = posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str())) return uv_translate_sys_error(status);
        sigset_t signals, mask;
        sigfillset(&signals);
        sigemptyset(&mask);
        posix_spawnattr_setsigdefault(&attributes, &signals);
        posix_spawnattr_setsigmask(&attributes, &mask);
        posix_spawnattr_setpgroup(&attributes, 0);
        return uv_translate_sys_error(posix_spawnattr_setflags(&attributes, flags | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF));
    }

    int launch(pid_t& leader, char* const* argv, char* const* env) {
        // Resolve PATH from the child's environment, after applying the working directory.
        auto* effective = env ? env : environ;
        auto spawn = [&](const char* file) {
            pid_t pid;
            auto status = posix_spawn(&pid, file, &actions, &attributes, argv, effective);
            if (status == 0) leader = pid;
            return status;
        };
        auto file = std::string_view(argv[0]);
        if (file.find('/') != file.npos) return uv_translate_sys_error(spawn(argv[0]));
        std::string_view path = "/bin:/usr/bin";
        for (auto* entry = effective; *entry; ++entry) if (std::string_view(*entry).starts_with("PATH=")) { path = *entry + 5; break; }
        int failure = ENOENT;
        auto next = path;
        for (;;) {
            auto colon = next.find(':');
            auto directory = next.substr(0, colon);
            auto candidate = directory.empty() ? std::string(file) : std::string(directory).append("/").append(file);
            auto status = spawn(candidate.c_str());
            if (status == 0) return 0;
            if (status == EACCES) failure = EACCES;
            else if (status != ENOENT && status != ENOTDIR) return uv_translate_sys_error(status);
            if (colon == next.npos) return uv_translate_sys_error(failure);
            next.remove_prefix(colon + 1);
        }
    }
};
#endif

} // namespace processGroup

struct ProcessGroup {
#ifdef _WIN32
    processGroup::Handle process, job;
    int stopSignal{};
    bool active() const { return job.value != nullptr; }

    int startWindows(char* const* argv, char* const* env, const std::string& cwd,
                     STARTUPINFOEXW& startup, BOOL inheritHandles, DWORD flags) {
        using namespace processGroup;
        Handle group{CreateJobObjectW(nullptr, nullptr)};
        if (!group.value) return uv_translate_sys_error(GetLastError());
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(group.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
            return uv_translate_sys_error(GetLastError());
        auto directory = wide(cwd);
        std::wstring path, command;
        auto environment = environmentBlock(env, path);
        auto file = executable(wide(argv[0]), directory, std::move(path));
        if (file.empty()) return UV_ENOENT;
        for (auto argument = argv; *argument; ++argument) quote(command, wide(*argument));
        PROCESS_INFORMATION launched{};
        flags |= CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
        if (!CreateProcessW(file.c_str(), command.data(), nullptr, nullptr, inheritHandles, flags,
                            environment.empty() ? nullptr : environment.data(), directory.empty() ? nullptr : directory.c_str(),
                            &startup.StartupInfo, &launched)) return uv_translate_sys_error(GetLastError());
        Handle child{launched.hProcess}, thread{launched.hThread};
        if (!AssignProcessToJobObject(group.value, child.value) || ResumeThread(thread.value) == static_cast<DWORD>(-1)) {
            auto failure = uv_translate_sys_error(GetLastError());
            TerminateProcess(child.value, 1);
            WaitForSingleObject(child.value, INFINITE);
            return failure;
        }
        process.value = child.release();
        job.value = group.release();
        return 0;
    }

    bool empty(int& error) {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
        if (QueryInformationJobObject(job.value, JobObjectBasicAccountingInformation, &accounting, sizeof(accounting), nullptr))
            return accounting.ActiveProcesses == 0;
        if (!error) error = uv_translate_sys_error(GetLastError());
        return true;
    }
#else
    pid_t leader = -1;
    bool active() const { return leader > 0; }
#endif

    int64_t pid() const {
#ifdef _WIN32
        return GetProcessId(process.value);
#else
        return leader;
#endif
    }

    int start(const std::array<uv_pipe_t*, 3>& streams, char* const* argv, char* const* env, const std::string& cwd) {
        processGroup::PipeFiles pipes;
        if (auto status = pipes.open(streams)) return status;
#ifdef _WIN32
        using namespace processGroup;
        std::array<Handle, 3> inherited;
        std::array<HANDLE, 3> handles;
        for (unsigned index = 0; index < handles.size(); ++index) {
            auto file = reinterpret_cast<HANDLE>(_get_osfhandle(pipes.child[index]));
            auto self = GetCurrentProcess();
            if (!DuplicateHandle(self, file, self, &inherited[index].value, 0, TRUE, DUPLICATE_SAME_ACCESS))
                return uv_translate_sys_error(GetLastError());
            handles[index] = inherited[index].value;
        }
        LaunchAttribute attribute;
        if (auto status = attribute.set(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(), sizeof(handles))) return status;
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = handles[0];
        startup.StartupInfo.hStdOutput = handles[1];
        startup.StartupInfo.hStdError = handles[2];
        startup.lpAttributeList = attribute.value;
        return startWindows(argv, env, cwd, startup, TRUE, CREATE_NO_WINDOW);
#else
        processGroup::SpawnSetup setup;
        if (auto status = setup.prepare(cwd, POSIX_SPAWN_SETPGROUP)) return status;
        for (int index = 0; index < 3; ++index)
            if (auto status = posix_spawn_file_actions_adddup2(&setup.actions, pipes.child[index], index)) return uv_translate_sys_error(status);
        return setup.launch(leader, argv, env);
#endif
    }

    int terminate(int signal) {
#ifdef _WIN32
        bool leaderRunning = WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT;
        if (!TerminateJobObject(job.value, 1)) return uv_translate_sys_error(GetLastError());
        if (leaderRunning) stopSignal = signal;
        return 0;
#else
        if (::kill(-leader, signal) == 0 || errno == ESRCH) return 0;
        return uv_translate_sys_error(errno);
#endif
    }

    bool observe(std::int64_t& code, std::int64_t& signal, int& error) {
#ifdef _WIN32
        auto ready = WaitForSingleObject(process.value, 0);
        if (ready == WAIT_TIMEOUT) return false;
        DWORD exit{};
        if (ready != WAIT_OBJECT_0 || !GetExitCodeProcess(process.value, &exit)) error = uv_translate_sys_error(GetLastError());
        code = exit;
        signal = stopSignal;
        return true;
#else
        // Keep the dead leader's PID reserved until the last operation on its process group.
        siginfo_t status{};
        if (waitid(P_PID, leader, &status, WEXITED | WNOHANG | WNOWAIT) != 0) {
            if (errno == EINTR) return false;
            error = uv_translate_sys_error(errno);
            leader = -1;
            return true;
        }
        if (!status.si_pid) return false;
        if (status.si_code == CLD_EXITED) code = status.si_status;
        else signal = status.si_status;
        return true;
#endif
    }

    bool close(int& error) {
#ifdef _WIN32
        if (!empty(error)) return false;
        CloseHandle(process.release());
        CloseHandle(job.release());
#else
        if (leader > 0) {
            while (waitpid(leader, nullptr, 0) < 0) {
                if (errno == EINTR) continue;
                if (!error) error = uv_translate_sys_error(errno);
                break;
            }
        }
        leader = -1;
#endif
        return true;
    }
};

} // namespace lyraRuntime
