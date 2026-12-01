#include "managed.h"
#include "strings.h"
#include "tasks.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

extern "C" std::uint8_t lyraResourceScopeAdopt(LyraTask* owner, LyraTask* cleanup);

namespace {

enum TerminalStatus { notTerminal = -1, busy = -2, invalid = -3 };
enum class Stream { Input, Output, Error };
enum class Mode { Raw, Cbreak, VirtualTerminal };

FILE* standard(Stream stream) {
    switch (stream) {
        case Stream::Input: return stdin;
        case Stream::Output: return stdout;
        case Stream::Error: return stderr;
    }
    std::abort();
}

#ifdef _WIN32
using TerminalHandle = HANDLE;
using SavedMode = DWORD;

TerminalHandle terminalHandle(Stream stream) {
    auto file = _fileno(standard(stream));
    return file < 0 ? INVALID_HANDLE_VALUE : reinterpret_cast<HANDLE>(_get_osfhandle(file));
}

int statusFrom(DWORD error) {
    return error == ERROR_INVALID_HANDLE || error == ERROR_INVALID_FUNCTION ? notTerminal : static_cast<int>(error);
}

int readMode(TerminalHandle file, SavedMode& mode) { return GetConsoleMode(file, &mode) ? 0 : statusFrom(GetLastError()); }
int applyMode(TerminalHandle file, const SavedMode& mode) { return SetConsoleMode(file, mode) ? 0 : statusFrom(GetLastError()); }

int duplicate(TerminalHandle from, TerminalHandle& to) {
    auto process = GetCurrentProcess();
    return DuplicateHandle(process, from, process, &to, 0, FALSE, DUPLICATE_SAME_ACCESS) ? 0 : statusFrom(GetLastError());
}

void release(TerminalHandle handle) { CloseHandle(handle); }

SavedMode desiredMode(SavedMode mode, Mode setting) {
    switch (setting) {
        case Mode::Raw: return (mode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)) | ENABLE_VIRTUAL_TERMINAL_INPUT;
        case Mode::Cbreak: return mode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
        case Mode::VirtualTerminal: return mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    }
    std::abort();
}
#else
using TerminalHandle = int;
using SavedMode = termios;

TerminalHandle terminalHandle(Stream stream) { return fileno(standard(stream)); }

int statusFrom(int error) { return error == ENOTTY || error == EBADF ? static_cast<int>(notTerminal) : error; }

int readMode(TerminalHandle file, SavedMode& mode) { return tcgetattr(file, &mode) == 0 ? 0 : statusFrom(errno); }

int applyMode(TerminalHandle file, const SavedMode& mode) {
    int changed;
    do { changed = tcsetattr(file, TCSANOW, &mode); } while (changed < 0 && errno == EINTR);
    return changed == 0 ? 0 : statusFrom(errno);
}

int duplicate(TerminalHandle from, TerminalHandle& to) {
    to = fcntl(from, F_DUPFD_CLOEXEC, 3);
    return to >= 0 ? 0 : statusFrom(errno);
}

void release(TerminalHandle handle) { close(handle); }

SavedMode desiredMode(SavedMode mode, Mode setting) {
    if (setting == Mode::Raw) cfmakeraw(&mode);
    if (setting == Mode::Cbreak) {
        mode.c_lflag &= ~(ICANON | ECHO | ECHONL);
        mode.c_cc[VMIN] = 1;
        mode.c_cc[VTIME] = 0;
    }
    return mode;
}
#endif

std::mutex modeLock;
bool modeInUse[2]{};

struct TerminalLease {
    SavedMode previous;
    TerminalHandle handle;
    unsigned slot;
};

int enter(TerminalLease& lease, Stream stream, Mode mode) {
    std::lock_guard lock(modeLock);
    lease.slot = stream == Stream::Input ? 0 : 1;
    if (modeInUse[lease.slot]) return busy;
    if (auto status = duplicate(terminalHandle(stream), lease.handle)) return status;
    auto status = readMode(lease.handle, lease.previous);
    if (!status) status = applyMode(lease.handle, desiredMode(lease.previous, mode));
    if (status) release(lease.handle);
    else modeInUse[lease.slot] = true;
    return status;
}

int leave(TerminalLease& lease) {
    std::lock_guard lock(modeLock);
    auto status = applyMode(lease.handle, lease.previous);
    release(lease.handle);
    modeInUse[lease.slot] = false;
    return status;
}

struct TerminalGeometry {
    std::int64_t status{}, columns{}, rows{};
};

TerminalGeometry sizeOf(Stream stream) {
    auto file = terminalHandle(stream);
#ifdef _WIN32
    SavedMode mode{};
    if (auto status = readMode(file, mode)) return {.status = status};
    // Screen geometry belongs to the output buffer even when requested via console input.
    if (stream == Stream::Input) {
        file = CreateFileW(L"CONOUT$", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return {.status = statusFrom(GetLastError())};
    }
    CONSOLE_SCREEN_BUFFER_INFO info{};
    auto status = GetConsoleScreenBufferInfo(file, &info) ? 0 : statusFrom(GetLastError());
    if (stream == Stream::Input) release(file);
    if (status) return {.status = status};
    return {0, info.srWindow.Right - info.srWindow.Left + 1, info.srWindow.Bottom - info.srWindow.Top + 1};
#else
    winsize size{};
    if (ioctl(file, TIOCGWINSZ, &size) != 0) return {.status = statusFrom(errno)};
    return {0, size.ws_col, size.ws_row};
#endif
}

}

extern "C" std::int64_t lyraTerminalModeEnter(std::int64_t stream, std::int64_t mode, LyraTask* owner) {
    auto target = static_cast<Stream>(stream);
    auto setting = static_cast<Mode>(mode);
    if ((setting == Mode::VirtualTerminal) == (target == Stream::Input)) return invalid;
#ifndef _WIN32
    // Unix terminal clients already send VT sequences directly. Avoid changing shared termios.
    if (setting == Mode::VirtualTerminal) {
        SavedMode original{};
        return readMode(terminalHandle(target), original);
    }
#endif
    auto* lease = lyraGcAllocTyped<TerminalLease>();
    lyraRuntime::GcNativeRoots keep(lease);
    if (auto status = enter(*lease, target, setting)) return status;
    auto* cleanup = lyraTaskCreate([](LyraTask* task, void* state) {
        if (auto status = leave(*static_cast<TerminalLease*>(state))) {
            auto message = std::string("could not restore terminal mode (code ").append(std::to_string(status)).append(")");
            auto* text = lyraStringFromBytes(message.data(), message.size());
            lyraRuntime::GcNativeRoots keep(text);
            lyraTaskFail(task, lyraExceptionCreate(text));
        } else lyraTaskComplete(task, nullptr);
    }, lease);
    lyraRuntime::GcNativeRoots keepCleanup(cleanup);
    if (lyraResourceScopeAdopt(owner, cleanup)) return 0;
    if (auto status = leave(*lease)) return status;
    return invalid;
}

extern "C" const TerminalGeometry* lyraTerminalSize(std::int64_t stream) {
    auto size = sizeOf(static_cast<Stream>(stream));
    auto* result = lyraGcAllocTyped<TerminalGeometry>();
    *result = size;
    return result;
}

extern "C" std::int64_t lyraTerminalSizeStatus(const TerminalGeometry* size) { return size->status; }
extern "C" std::int64_t lyraTerminalSizeColumns(const TerminalGeometry* size) { return size->columns; }
extern "C" std::int64_t lyraTerminalSizeRows(const TerminalGeometry* size) { return size->rows; }
