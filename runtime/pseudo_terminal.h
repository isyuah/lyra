#pragma once

#include "process_group.h"

#include <cstdlib>

#ifndef _WIN32
#include <sys/ioctl.h>
#include <termios.h>
#endif

namespace lyraRuntime {

inline bool validTerminalDimensions(std::int64_t columns, std::int64_t rows) {
    return columns > 0 && columns <= 32767 && rows > 0 && rows <= 32767;
}

class PseudoTerminal {
public:
    int start(ProcessGroup& group, uv_pipe_t& input, uv_pipe_t& output, char* const* argv, char* const* env,
            const std::string& cwd, std::int64_t columns, std::int64_t rows) {
#ifdef _WIN32
        const auto& functions = api();
        if (!functions.create || !functions.resize || !functions.close) return UV_ENOSYS;
        processGroup::PipeFiles endpoints;
        if (auto status = endpoints.open(std::array{&input, &output})) return status;
        auto terminalInput = reinterpret_cast<HANDLE>(_get_osfhandle(endpoints.child[0]));
        auto terminalOutput = reinterpret_cast<HANDLE>(_get_osfhandle(endpoints.child[1]));
        auto status = functions.create(dimensions(columns, rows), terminalInput, terminalOutput, 0, &console);
        if (FAILED(status)) return translate(status);
        processGroup::LaunchAttribute attribute;
        if (auto error = attribute.set(PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console, sizeof(console))) return error;
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        // Clear the inherited standard handles so the client uses its ConPTY console handles.
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.lpAttributeList = attribute.value;
        return group.startWindows(argv, env, cwd, startup, FALSE, 0);
#else
        auto master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (master < 0) return uv_translate_sys_error(errno);
        struct Master { int fd; ~Master() { if (fd >= 0) ::close(fd); } } owner{master};
        if (grantpt(master) != 0 || unlockpt(master) != 0) return uv_translate_sys_error(errno);
        std::array<char, 256> slave;
        if (auto status = ptsname_r(master, slave.data(), slave.size())) return uv_translate_sys_error(status);
        if (auto status = setSize(master, columns, rows)) return status;
        auto writer = fcntl(master, F_DUPFD_CLOEXEC, 3);
        if (writer < 0) return uv_translate_sys_error(errno);
        Master writeOwner{writer};
        if (auto status = uv_pipe_open(&input, writer)) return status;
        writeOwner.fd = -1;
        if (auto status = uv_pipe_open(&output, master)) return status;
        owner.fd = -1;

        processGroup::SpawnSetup setup;
        if (auto status = setup.prepare(cwd, POSIX_SPAWN_SETSID)) return status;
        // The child is now a session leader. Opening the slave acquires its controlling terminal.
        if (auto status = posix_spawn_file_actions_addopen(&setup.actions, 0, slave.data(), O_RDWR, 0))
            return uv_translate_sys_error(status);
        for (int fd : {1, 2})
            if (auto status = posix_spawn_file_actions_adddup2(&setup.actions, 0, fd)) return uv_translate_sys_error(status);
        return setup.launch(group.leader, argv, env);
#endif
    }

    int resize(uv_pipe_t& output, std::int64_t columns, std::int64_t rows) {
#ifdef _WIN32
        return console ? translate(api().resize(console, dimensions(columns, rows))) : UV_EBADF;
#else
        uv_os_fd_t fd;
        if (auto status = uv_fileno(reinterpret_cast<uv_handle_t*>(&output), &fd)) return status;
        return setSize(fd, columns, rows);
#endif
    }

    void close() {
#ifdef _WIN32
        if (console) api().close(std::exchange(console, nullptr));
#endif
    }

#ifdef _WIN32
    bool open() const { return console != nullptr; }

    int finishOutput(uv_async_t& finished) {
        // Older versions may block flushing the final frame. Keep the reactor free to drain the pipe.
        auto* work = new CloseWork{console, &finished};
        if (TrySubmitThreadpoolCallback(closeOnWorker, work, nullptr)) {
            console = nullptr;
            return 0;
        }
        auto status = uv_translate_sys_error(GetLastError());
        delete work;
        return status;
    }
#endif

private:
#ifdef _WIN32
    struct ConPtyApi {
        using Create = HRESULT (WINAPI*)(COORD, HANDLE, HANDLE, DWORD, HPCON*);
        using Resize = HRESULT (WINAPI*)(HPCON, COORD);
        using Close = void (WINAPI*)(HPCON);
        Create create;
        Resize resize;
        Close close;
    };

    struct CloseWork { HPCON console; uv_async_t* finished; };

    HPCON console{};

    static const ConPtyApi& api() {
        static const auto functions = [] {
            auto kernel = GetModuleHandleW(L"kernel32.dll");
            return ConPtyApi{
                reinterpret_cast<ConPtyApi::Create>(GetProcAddress(kernel, "CreatePseudoConsole")),
                reinterpret_cast<ConPtyApi::Resize>(GetProcAddress(kernel, "ResizePseudoConsole")),
                reinterpret_cast<ConPtyApi::Close>(GetProcAddress(kernel, "ClosePseudoConsole")),
            };
        }();
        return functions;
    }

    static void CALLBACK closeOnWorker(PTP_CALLBACK_INSTANCE instance, void* data) {
        CallbackMayRunLong(instance);
        auto* work = static_cast<CloseWork*>(data);
        api().close(work->console);
        auto* finished = work->finished;
        delete work;
        if (uv_async_send(finished) != 0) std::abort();
    }

    static COORD dimensions(std::int64_t columns, std::int64_t rows) {
        return {static_cast<SHORT>(columns), static_cast<SHORT>(rows)};
    }

    static int translate(HRESULT status) {
        if (SUCCEEDED(status)) return 0;
        return HRESULT_FACILITY(status) == FACILITY_WIN32 ? uv_translate_sys_error(HRESULT_CODE(status)) : UV_EIO;
    }
#else
    static int setSize(int fd, std::int64_t columns, std::int64_t rows) {
        winsize size{static_cast<unsigned short>(rows), static_cast<unsigned short>(columns), 0, 0};
        return ioctl(fd, TIOCSWINSZ, &size) == 0 ? 0 : uv_translate_sys_error(errno);
    }
#endif
};

}
