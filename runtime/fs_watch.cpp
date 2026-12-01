#include "fs_native.h"
#include "native_async.h"
#include "strings.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#ifndef _WIN32
#include <cerrno>
#include <sys/inotify.h>
#include <unistd.h>
#endif

namespace {

using namespace lyraRuntime::fs;
using lyraRuntime::GcBlocking;
using lyraRuntime::GcCallbackScope;
using lyraRuntime::GcNativeRoots;

enum class CallKind { Open, Next, Close };
enum class ChangeKind : int64_t { Created, Modified, Removed, Rescan };

struct Watcher;
struct WatchHandle { Watcher* watcher; };

struct WatchResult {
    WatchHandle* handle{};
    const void* name{};
    int status{};
    ChangeKind kind{};
};

struct WatchCall {
    CallKind kind;
    WatchHandle* handle;
    WatchResult** box;
    LyraTask* scope;
    const void* path;
    const void* filter;
    int64_t capacity;
    LyraNativeAsync* operation{};

    WatchResult& result() { return **box; }
    void complete() { lyraNativeComplete(operation, box); }
};

LyraTask* makeCall(CallKind kind, WatchHandle* handle, const void* directory = nullptr, const void* filter = nullptr,
    int64_t capacity = 0, LyraTask* scope = nullptr);

std::string_view text(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }

struct Change { ChangeKind kind; std::string name; };

struct Watcher {
    // Submission and cancellation can come from any executor. Only the inbox callback touches the native watch.
    std::mutex commands;
    bool accepting{}, nextPending{};
    WatchCall *queuedNext{}, *queuedClose{};
    uv_async_t inbox{};

    LyraGcRoot* keep{};
    WatchCall *opening{}, *waiting{}, *closing{};
    unsigned handles{};
    bool rescanning{}, stopping{};
    int terminal{};
    std::size_t capacity{};
    std::deque<Change> events;

#ifdef _WIN32
    HANDLE directory{INVALID_HANDLE_VALUE};
    OVERLAPPED notification{};
    PTP_WAIT wait{};
    bool pendingIo{}, caseSensitive{};
    std::atomic<bool> notified{};
    std::wstring fileFilter;
    alignas(DWORD) std::array<std::byte, 65536> buffer;

    int arm();
    void receive();
    void readEvents(DWORD size);
#else
    int descriptor{-1};
    uv_poll_t poll{};
    bool pollOpen{};
    std::string fileFilter;

    void receive();
#endif

    bool submit(WatchCall& call);
    void wake() { if (uv_async_send(&inbox) != 0) std::abort(); }
    void cancel() {
        std::lock_guard lock(commands);
        if (accepting) wake();
    }
    void run();
    void finishOpen();
    void deliver();
    void stop();
    void backendStopped();
    static void closed(uv_handle_t* handle);

    int openNative(std::string_view path, std::string_view filter);
    void stopNative();
    void loseEvents(int status = 0);
    void addEvent(ChangeKind kind, std::string_view name);
};

bool Watcher::submit(WatchCall& call) {
    std::lock_guard lock(commands);
    if (call.kind == CallKind::Open) {
        auto* loop = lyraNativeLoop(call.operation);
        const auto status = uv_async_init(loop, &inbox, [](uv_async_t* handle) {
            GcCallbackScope gc;
            static_cast<Watcher*>(handle->data)->run();
        });
        if (status < 0) { call.result().status = metadataStatus(status); return false; }
        inbox.data = this;
        keep = lyraGcRootCreate(call.handle);
        opening = &call;
        accepting = true;
        handles = 1;
    } else {
        if (!accepting) {
            if (call.kind == CallKind::Next) call.result().status = fileClosed;
            return false;
        }
        if (call.kind == CallKind::Next) {
            if (nextPending) { call.result().status = fileBusy; return false; }
            nextPending = true;
            queuedNext = &call;
        } else queuedClose = &call;
    }
    wake();
    return true;
}

void Watcher::run() {
    if (opening && !stopping) { finishOpen(); return; }
    {
        std::lock_guard lock(commands);
        if (queuedNext) waiting = std::exchange(queuedNext, nullptr);
        if (queuedClose) {
            closing = std::exchange(queuedClose, nullptr);
            accepting = false;
        }
    }
    if (closing && !stopping) stop();
#ifdef _WIN32
    if (notified.exchange(false, std::memory_order_acq_rel)) receive();
#endif
    if (!stopping) deliver();
}

void Watcher::finishOpen() {
    const auto directory = text(opening->path);
    const auto filter = text(opening->filter);
    if (lyraNativeCancelled(opening->operation)) { stop(); return; }
    if (directory.empty() || directory.find('\0') != directory.npos || opening->capacity <= 0 ||
        static_cast<uint64_t>(opening->capacity) > SIZE_MAX) {
        opening->result().status = fileInvalid;
        stop();
        return;
    }
    capacity = static_cast<std::size_t>(opening->capacity);
    const auto status = openNative(directory, filter);
    if (status == 0) {
        auto* cleanup = makeCall(CallKind::Close, opening->handle);
        GcNativeRoots roots(cleanup);
        if (lyraNativeTryComplete(opening->operation, opening->box, cleanup, opening->scope)) {
            opening = nullptr;
            return;
        }
    }
    opening->result().status = status ? status : fileClosed;
    stop();
}

void Watcher::loseEvents(int status) {
    events.clear();
    rescanning = true;
    if (status) terminal = status;
}

void Watcher::addEvent(ChangeKind kind, std::string_view name) {
    if (rescanning) return;
    if (events.size() == capacity) loseEvents();
    else events.push_back({kind, std::string(name)});
}

void Watcher::deliver() {
    if (!waiting) return;
    if (!rescanning && events.empty() && !terminal && !lyraNativeCancelled(waiting->operation)) return;
    auto* call = std::exchange(waiting, nullptr);
    GcNativeRoots roots(call);
    const auto marker = rescanning;
    const auto change = !events.empty();
    if (marker) call->result().kind = ChangeKind::Rescan;
    else if (change) {
        const auto& event = events.front();
        const auto* name = lyraStringFromBytes(event.name.data(), event.name.size());
        lyraRuntime::gcWrite(&call->result());
        call->result().kind = event.kind;
        call->result().name = name;
    } else call->result().status = terminal;
    {
        std::lock_guard lock(commands);
        nextPending = false;
    }
    if (lyraNativeTryComplete(call->operation, call->box)) {
        if (marker) rescanning = false;
        else if (change) events.pop_front();
    } else call->complete();
}

void Watcher::stop() {
    {
        std::lock_guard lock(commands);
        accepting = false;
    }
    stopping = true;
    if (auto* call = std::exchange(waiting, nullptr)) {
        call->result().status = fileClosed;
        call->complete();
    }
    events.clear();
    stopNative();
}

void Watcher::backendStopped() { uv_close(reinterpret_cast<uv_handle_t*>(&inbox), closed); }

void Watcher::closed(uv_handle_t* handle) {
    GcCallbackScope gc;
    auto& watch = *static_cast<Watcher*>(handle->data);
    if (--watch.handles) return;
    if (auto* call = std::exchange(watch.opening, nullptr)) call->complete();
    if (auto* call = std::exchange(watch.closing, nullptr)) call->complete();
    lyraGcRootDrop(std::exchange(watch.keep, nullptr));
}

#ifdef _WIN32
std::wstring wideName(std::string_view value) {
    if (value.empty() || value.size() > INT32_MAX) return {};
    const auto length = static_cast<int>(value.size());
    const auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), length, nullptr, 0);
    if (!count) return {};
    std::wstring result(count, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), length, result.data(), count);
    return result;
}

int Watcher::openNative(std::string_view path, std::string_view filter) {
    auto name = wideName(path);
    fileFilter = wideName(filter);
    if (name.empty() || (!filter.empty() && fileFilter.empty())) return fileInvalidUtf8;
    GcBlocking blocked;
    directory = CreateFileW(name.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (directory == INVALID_HANDLE_VALUE) return windowsStatus(GetLastError());
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(directory, &info)) return windowsStatus(GetLastError());
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return fileInvalid;
    FILE_CASE_SENSITIVE_INFO caseInfo{};
    if (!fileFilter.empty() && GetFileInformationByHandleEx(directory, FileCaseSensitiveInfo, &caseInfo, sizeof(caseInfo)))
        caseSensitive = (caseInfo.Flags & FILE_CS_FLAG_CASE_SENSITIVE_DIR) != 0;
    notification.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!notification.hEvent) return windowsStatus(GetLastError());
    wait = CreateThreadpoolWait([](PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT) {
        auto& watch = *static_cast<Watcher*>(context);
        watch.notified.store(true, std::memory_order_release);
        watch.wake();
    }, this, nullptr);
    if (!wait) return windowsStatus(GetLastError());
    return arm();
}

int Watcher::arm() {
    auto* event = notification.hEvent;
    ResetEvent(event);
    notification = {.hEvent = event};
    constexpr DWORD flags = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
        FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SECURITY;
    if (!ReadDirectoryChangesW(directory, buffer.data(), static_cast<DWORD>(buffer.size()), FALSE, flags, nullptr, &notification, nullptr)) {
        const auto status = GetLastError();
        if (status != ERROR_IO_PENDING) return windowsStatus(status);
    }
    pendingIo = true;
    SetThreadpoolWait(wait, event, nullptr);
    return 0;
}

void Watcher::receive() {
    DWORD size{};
    const auto success = GetOverlappedResult(directory, &notification, &size, FALSE);
    const auto status = success ? ERROR_SUCCESS : GetLastError();
    pendingIo = false;
    if (stopping) { stopNative(); return; }
    if (status == ERROR_NOTIFY_ENUM_DIR || status == ERROR_MORE_DATA || (success && size == 0)) loseEvents();
    else if (!success) { loseEvents(windowsStatus(status)); return; }
    else readEvents(size);
    if (const auto error = arm()) loseEvents(error);
}

void Watcher::readEvents(DWORD size) {
    std::size_t offset = 0;
    constexpr auto header = offsetof(FILE_NOTIFY_INFORMATION, FileName);
    for (;;) {
        if (size - offset < header) { loseEvents(); return; }
        const auto& entry = *reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer.data() + offset);
        const auto length = entry.FileNameLength / sizeof(wchar_t);
        if (length == 0 || entry.FileNameLength % sizeof(wchar_t) || entry.FileNameLength > size - offset - header) {
            loseEvents();
            return;
        }
        if (!rescanning && (fileFilter.empty() || CompareStringOrdinal(entry.FileName, static_cast<int>(length),
            fileFilter.data(), static_cast<int>(fileFilter.size()), !caseSensitive) == CSTR_EQUAL)) {
            const auto sizeUtf8 = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry.FileName, static_cast<int>(length),
                nullptr, 0, nullptr, nullptr);
            if (!sizeUtf8) { loseEvents(); return; }
            std::string name(sizeUtf8, '\0');
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry.FileName, static_cast<int>(length), name.data(), sizeUtf8, nullptr, nullptr);
            switch (entry.Action) {
                case FILE_ACTION_ADDED: case FILE_ACTION_RENAMED_NEW_NAME: addEvent(ChangeKind::Created, name); break;
                case FILE_ACTION_REMOVED: case FILE_ACTION_RENAMED_OLD_NAME: addEvent(ChangeKind::Removed, name); break;
                case FILE_ACTION_MODIFIED: addEvent(ChangeKind::Modified, name); break;
                default: loseEvents();
            }
        }
        if (!entry.NextEntryOffset) return;
        if (entry.NextEntryOffset % alignof(DWORD) || entry.NextEntryOffset < header + entry.FileNameLength ||
            entry.NextEntryOffset > size - offset) { loseEvents(); return; }
        offset += entry.NextEntryOffset;
    }
}

void Watcher::stopNative() {
    if (pendingIo) {
        CancelIoEx(directory, &notification);
        return;
    }
    if (wait) {
        SetThreadpoolWait(wait, nullptr, nullptr);
        WaitForThreadpoolWaitCallbacks(wait, TRUE);
        CloseThreadpoolWait(wait);
    }
    if (notification.hEvent) CloseHandle(notification.hEvent);
    if (directory != INVALID_HANDLE_VALUE) CloseHandle(directory);
    backendStopped();
}
#else
int Watcher::openNative(std::string_view path, std::string_view filter) {
    const std::string name(path);
    fileFilter = filter;
    descriptor = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (descriptor < 0) return metadataStatus(uv_translate_sys_error(errno));
    constexpr uint32_t flags = IN_CREATE | IN_DELETE | IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_MOVED_FROM |
        IN_MOVED_TO | IN_MOVE_SELF | IN_DELETE_SELF | IN_ONLYDIR;
    {
        GcBlocking blocked;
        if (inotify_add_watch(descriptor, name.c_str(), flags) < 0) return metadataStatus(uv_translate_sys_error(errno));
    }
    if (const auto status = uv_poll_init(inbox.loop, &poll, descriptor); status < 0) return metadataStatus(status);
    ++handles;
    pollOpen = true;
    poll.data = this;
    return metadataStatus(uv_poll_start(&poll, UV_READABLE, [](uv_poll_t* handle, int status, int) {
        GcCallbackScope gc;
        auto& watch = *static_cast<Watcher*>(handle->data);
        if (status) {
            uv_poll_stop(handle);
            watch.loseEvents(metadataStatus(status));
        } else watch.receive();
        watch.deliver();
    }));
}

void Watcher::receive() {
    alignas(inotify_event) std::array<std::byte, 65536> buffer;
    ssize_t count;
    do { count = read(descriptor, buffer.data(), buffer.size()); } while (count < 0 && errno == EINTR);
    if (count < 0 && errno == EAGAIN) return;
    if (count <= 0) {
        uv_poll_stop(&poll);
        loseEvents(count == 0 ? fileClosed : metadataStatus(uv_translate_sys_error(errno)));
        return;
    }
    for (std::size_t offset = 0; offset < static_cast<std::size_t>(count);) {
        const auto& entry = *reinterpret_cast<const inotify_event*>(buffer.data() + offset);
        offset += sizeof(entry) + entry.len;
        if (entry.mask & (IN_DELETE_SELF | IN_IGNORED | IN_UNMOUNT)) {
            uv_poll_stop(&poll);
            loseEvents(fileClosed);
            return;
        }
        if (entry.mask & (IN_Q_OVERFLOW | IN_MOVE_SELF)) { loseEvents(); continue; }
        if (!entry.len || rescanning) continue;
        const std::string_view name(entry.name, std::strlen(entry.name));
        if (!fileFilter.empty() && fileFilter != name) continue;
        if (entry.mask & (IN_CREATE | IN_MOVED_TO)) addEvent(ChangeKind::Created, name);
        else if (entry.mask & (IN_DELETE | IN_MOVED_FROM)) addEvent(ChangeKind::Removed, name);
        else addEvent(ChangeKind::Modified, name);
    }
}

void Watcher::stopNative() {
    if (pollOpen) {
        uv_poll_stop(&poll);
        uv_close(reinterpret_cast<uv_handle_t*>(&poll), closed);
    }
    if (descriptor >= 0) close(descriptor);
    backendStopped();
}
#endif

LyraTask* makeCall(CallKind kind, WatchHandle* handle, const void* path, const void* filter, int64_t capacity, LyraTask* scope) {
    GcNativeRoots roots(handle, path, filter, scope);
    WatchResult** box = nullptr;
    GcNativeRoots keepBox(box);
    if (kind != CallKind::Close) {
        auto* result = ::new (lyraGcAllocTyped<WatchResult, offsetof(WatchResult, handle), offsetof(WatchResult, name)>())
            WatchResult{kind == CallKind::Open ? handle : nullptr};
        GcNativeRoots keepResult(result);
        box = lyraGcAllocRefs<WatchResult*>();
        *box = result;
    }
    auto* call = ::new (lyraGcAllocTyped<WatchCall, offsetof(WatchCall, handle), offsetof(WatchCall, box), offsetof(WatchCall, scope),
        offsetof(WatchCall, path), offsetof(WatchCall, filter), offsetof(WatchCall, operation)>()) WatchCall{kind, handle, box, scope, path, filter, capacity};
    GcNativeRoots keepCall(call);
    return lyraTaskNative([](LyraNativeAsync* operation, void* data) {
        auto& call = *static_cast<WatchCall*>(data);
        lyraRuntime::gcWrite(&call);
        call.operation = operation;
        return call.handle->watcher->submit(call);
    }, [](void* data) { static_cast<WatchCall*>(data)->handle->watcher->cancel(); }, call, box);
}

}

extern "C" LyraTask* lyraFsWatchOpen(const void* directory, const void* filter, int64_t capacity, LyraTask* scope) {
    GcNativeRoots roots(directory, filter, scope);
    auto* handle = ::new (lyraGcAllocTyped<WatchHandle>()) WatchHandle{new Watcher{}};
    GcNativeRoots keep(handle);
    lyraGcFinalizeUnordered(handle, [](void* value, void*) { delete static_cast<WatchHandle*>(value)->watcher; });
    return makeCall(CallKind::Open, handle, directory, filter, capacity, scope);
}

extern "C" LyraTask* lyraFsWatchNext(WatchHandle* handle) { return makeCall(CallKind::Next, handle); }
extern "C" int64_t lyraFsWatchStatus(const WatchResult* result) { return result->status; }
extern "C" int64_t lyraFsWatchKind(const WatchResult* result) { return static_cast<int64_t>(result->kind); }
extern "C" const void* lyraFsWatchName(const WatchResult* result) { return result->name; }
extern "C" WatchHandle* lyraFsWatchOpened(const WatchResult* result) { return result->handle; }
