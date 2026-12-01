#pragma once

#include "managed.h"

#include <uv.h>

struct LyraIoPosition {
    int status;
    int64_t offset;
};

namespace lyraRuntime::fs {

enum FileStatus : int {
    fileEof = -1, fileClosed = -2, fileBusy = -3, fileInvalid = -4, fileInvalidUtf8 = -5,
    fileLineTooLong = -6, fileLimitExceeded = -7, fileUnsupported = -8, filePermission = -9,
    fileCrossDevice = -10, fileNotFound = -11
};

struct FsRequest {
    uv_fs_t request{};
    ~FsRequest() { uv_fs_req_cleanup(&request); }
};

inline LyraIoPosition* position(int status, int64_t offset = 0) {
    auto* result = lyraGcAllocTyped<LyraIoPosition>();
    *result = {status, offset};
    return result;
}

inline int fsStatus(int status) { return status < 0 ? -status : 0; }

inline int metadataStatus(int status) {
    switch (status) {
        case UV_ENOSYS: case UV_ENOTSUP: return fileUnsupported;
        case UV_EACCES: case UV_EPERM: return filePermission;
        case UV_EXDEV: return fileCrossDevice;
        case UV_ENOENT: return fileNotFound;
        default: return fsStatus(status);
    }
}

#ifdef _WIN32
inline int windowsStatus(DWORD status) {
    if (status == ERROR_PRIVILEGE_NOT_HELD) return filePermission;
    return metadataStatus(uv_translate_sys_error(status));
}
#endif

}
