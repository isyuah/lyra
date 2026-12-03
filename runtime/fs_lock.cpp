#include "fs_native.h"
#include "strings.h"

#include <cerrno>
#include <mutex>
#include <new>
#include <string>
#include <sys/stat.h>
#include <utility>

#ifdef _WIN32
#include <io.h>
#else
#include <sys/file.h>
#endif

namespace {

using namespace lyraRuntime;
using namespace lyraRuntime::fs;

int lockFile(uv_file file, bool exclusive) {
#ifdef _WIN32
    OVERLAPPED start{};
    const auto flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    if (LockFileEx(reinterpret_cast<HANDLE>(_get_osfhandle(file)), flags, 0, MAXDWORD, MAXDWORD, &start)) return 0;
    const auto error = GetLastError();
    return error == ERROR_LOCK_VIOLATION ? fileBusy : windowsStatus(error);
#else
    int status;
    do { status = flock(file, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB); } while (status < 0 && errno == EINTR);
    if (status == 0) return 0;
    return errno == EWOULDBLOCK ? fileBusy : metadataStatus(uv_translate_sys_error(errno));
#endif
}

int closeFile(uv_file file) {
    FsRequest request;
    return metadataStatus(uv_fs_close(nullptr, &request.request, file, nullptr));
}

struct FileLock {
    std::mutex mutex;
    uv_file file = -1;

    int close() {
        if (file < 0) return 0;
        int released = 0;
#ifdef _WIN32
        OVERLAPPED start{};
        if (!UnlockFileEx(reinterpret_cast<HANDLE>(_get_osfhandle(file)), 0, MAXDWORD, MAXDWORD, &start))
            released = windowsStatus(GetLastError());
#endif
        const auto closed = closeFile(std::exchange(file, -1));
        return released ? released : closed;
    }
};

}

extern "C" FileLock* lyraFsNewLock() {
    auto* lock = ::new (lyraGcAllocAtomic(sizeof(FileLock))) FileLock;
    GcNativeRoots roots(lock);
    lyraGcFinalizeUnordered(lock, [](void* object, void*) {
        auto* lock = static_cast<FileLock*>(object);
        { GcBlocking blocked; lock->close(); }
        lock->~FileLock();
    });
    return lock;
}

extern "C" int64_t lyraFsTryLock(FileLock* lock, const void* path, uint8_t exclusive, uint8_t create) {
    const std::string name(lyraStringBytes(path), lyraStringLength(path));
    if (name.empty() || name.find('\0') != name.npos) return fileInvalid;
    GcNativeRoots roots(lock);
    GcBlocking blocked;
    std::lock_guard guard(lock->mutex);
    FsRequest open;
    const auto access = exclusive ? UV_FS_O_RDWR : UV_FS_O_RDONLY;
    const auto flags = access | UV_FS_O_NONBLOCK | (create ? UV_FS_O_CREAT : 0);
    const auto file = uv_fs_open(nullptr, &open.request, name.c_str(), flags, 0666, nullptr);
    if (file < 0) return metadataStatus(file);
    FsRequest info;
    const auto inspected = uv_fs_fstat(nullptr, &info.request, file, nullptr);
    const auto status = inspected < 0 ? metadataStatus(inspected) :
        (info.request.statbuf.st_mode & S_IFMT) == S_IFREG ? lockFile(file, exclusive != 0) : fileInvalid;
    if (status == 0) lock->file = file;
    else closeFile(file);
    return status;
}

extern "C" int64_t lyraFsLockClose(FileLock* lock) {
    GcNativeRoots roots(lock);
    GcBlocking blocked;
    std::lock_guard guard(lock->mutex);
    return lock->close();
}
