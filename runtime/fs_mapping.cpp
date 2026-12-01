#include "byte_buffer.h"
#include "fs_native.h"
#include "strings.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <new>
#include <string>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#else
#include <cerrno>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace {

using namespace lyraRuntime::fs;
using lyraRuntime::BufferLease;
using lyraRuntime::GcBlocking;
using lyraRuntime::GcNativeRoots;

struct Mapping {
    std::mutex mutex;
    uv_file file{-1};
    char* address{};
    std::size_t bias{}, extent{};
    int64_t size{};
    int status{};
    bool writable{};

    ~Mapping() { close(); }
    int open(const char* path, int64_t offset, int64_t length);
    void close();
    int sync();
    LyraIoPosition transfer(int64_t offset, const LyraByteSlice& slice, bool writing);
};

#ifdef _WIN32
HANDLE nativeFile(uv_file file) { return reinterpret_cast<HANDLE>(_get_osfhandle(file)); }

std::size_t offsetAlignment() {
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    return system.dwAllocationGranularity;
}

int mapRegion(Mapping& mapping, uint64_t aligned) {
    auto* section = CreateFileMappingW(nativeFile(mapping.file), nullptr, mapping.writable ? PAGE_READWRITE : PAGE_READONLY, 0, 0, nullptr);
    if (!section) return windowsStatus(GetLastError());
    mapping.address = static_cast<char*>(MapViewOfFile(section, mapping.writable ? FILE_MAP_WRITE : FILE_MAP_READ,
        static_cast<DWORD>(aligned >> 32), static_cast<DWORD>(aligned), mapping.extent));
    const auto status = mapping.address ? 0 : windowsStatus(GetLastError());
    CloseHandle(section);
    return status;
}

LyraIoPosition copyRegion(char* mapped, char* buffer, std::size_t count, bool writing) {
    SIZE_T copied{};
    const auto process = GetCurrentProcess();
    const auto ok = writing ? WriteProcessMemory(process, mapped, buffer, count, &copied)
                            : ReadProcessMemory(process, mapped, buffer, count, &copied);
    return {ok ? 0 : windowsStatus(GetLastError()), static_cast<int64_t>(copied)};
}
#else
std::size_t offsetAlignment() { return static_cast<std::size_t>(sysconf(_SC_PAGESIZE)); }

int mapRegion(Mapping& mapping, uint64_t aligned) {
    static_assert(sizeof(off_t) >= sizeof(int64_t));
    auto* address = mmap(nullptr, mapping.extent, PROT_READ | (mapping.writable ? PROT_WRITE : 0), MAP_SHARED,
        mapping.file, static_cast<off_t>(aligned));
    if (address == MAP_FAILED) return metadataStatus(uv_translate_sys_error(errno));
    mapping.address = static_cast<char*>(address);
    return 0;
}

LyraIoPosition copyRegion(char* mapped, char* buffer, std::size_t count, bool writing) {
    // A kernel copy reports an unavailable mapped page as an error instead of delivering SIGBUS to Lyra.
    iovec local{buffer, count}, remote{mapped, count};
    const auto copied = writing ? process_vm_writev(getpid(), &local, 1, &remote, 1, 0)
                                : process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (copied < 0) return {metadataStatus(uv_translate_sys_error(errno)), 0};
    return {static_cast<std::size_t>(copied) == count ? 0 : fsStatus(UV_EIO), copied};
}
#endif

int Mapping::open(const char* path, int64_t offset, int64_t length) {
    FsRequest request;
    const auto flags = (writable ? UV_FS_O_RDWR : UV_FS_O_RDONLY) | UV_FS_O_NONBLOCK;
    const auto opened = uv_fs_open(nullptr, &request.request, path, flags, 0, nullptr);
    if (opened < 0) return metadataStatus(opened);
    file = opened;
    FsRequest info;
    if (const auto inspected = uv_fs_fstat(nullptr, &info.request, file, nullptr); inspected < 0) return metadataStatus(inspected);
    const auto& attributes = info.request.statbuf;
    if ((attributes.st_mode & S_IFMT) != S_IFREG) return fileInvalid;
    if (attributes.st_size > INT64_MAX) return fileLimitExceeded;
    const auto available = static_cast<int64_t>(attributes.st_size);
    if (offset < 0 || offset > available || length < -1 || length > available - offset) return fileInvalid;
    size = length < 0 ? available - offset : length;
    if (size == 0) return 0;
    const auto alignment = offsetAlignment();
    bias = static_cast<uint64_t>(offset) % alignment;
    if (static_cast<uint64_t>(size) > SIZE_MAX - bias) return fileLimitExceeded;
    extent = static_cast<std::size_t>(size) + bias;
    return mapRegion(*this, static_cast<uint64_t>(offset) - bias);
}

void Mapping::close() {
    if (address) {
#ifdef _WIN32
        UnmapViewOfFile(address);
#else
        munmap(address, extent);
#endif
        address = nullptr;
    }
    if (file >= 0) {
        FsRequest request;
        uv_fs_close(nullptr, &request.request, file, nullptr);
        file = -1;
    }
}

int Mapping::sync() {
    if (file < 0) return fileClosed;
    if (!writable) return fileInvalid;
    if (address) {
#ifdef _WIN32
        if (!FlushViewOfFile(address, extent)) return windowsStatus(GetLastError());
#else
        if (msync(address, extent, MS_SYNC) < 0) return metadataStatus(uv_translate_sys_error(errno));
#endif
    }
    FsRequest request;
    return metadataStatus(uv_fs_fsync(nullptr, &request.request, file, nullptr));
}

LyraIoPosition Mapping::transfer(int64_t offset, const LyraByteSlice& slice, bool writing) {
    if (file < 0) return {fileClosed, 0};
    if (offset < 0 || offset > size || (writing && !writable)) return {fileInvalid, 0};
    if (!slice.size) return {0, 0};
    const auto available = static_cast<std::size_t>(size - offset);
    if (writing && slice.size > available) return {fileInvalid, 0};
    if (!available) return {fileEof, 0};
    BufferLease lease(slice, !writing);
    if (!lease) return {fileBusy, 0};
    auto* buffer = writing ? const_cast<char*>(lease.data()) : lease.writableData();
    const auto count = std::min(slice.size, available);
    auto result = copyRegion(address + bias + static_cast<std::size_t>(offset), buffer, count, writing);
    if (result.status == 0 && count < slice.size) result.status = fileEof;
    return result;
}

}

extern "C" Mapping* lyraFsMapOpen(const void* path, int64_t offset, int64_t length, uint8_t writable) {
    GcNativeRoots roots(path);
    auto* mapping = ::new (lyraGcAllocTyped<Mapping>()) Mapping{};
    GcNativeRoots keep(mapping);
    lyraGcFinalizeUnordered(mapping, [](void* object, void*) { static_cast<Mapping*>(object)->~Mapping(); });
    mapping->writable = writable != 0;
    const std::string name(lyraStringBytes(path), lyraStringLength(path));
    if (name.empty() || name.find('\0') != name.npos) mapping->status = fileInvalid;
    else {
        GcBlocking blocked;
        mapping->status = mapping->open(name.c_str(), offset, length);
        if (mapping->status) mapping->close();
    }
    return mapping;
}

extern "C" int64_t lyraFsMapStatus(const Mapping* mapping) { return mapping->status; }
extern "C" int64_t lyraFsMapSize(const Mapping* mapping) { return mapping->size; }

extern "C" LyraIoPosition* lyraFsMapTransfer(Mapping* mapping, int64_t offset, const LyraByteSlice* slice, uint8_t writing) {
    GcNativeRoots roots(mapping, slice);
    LyraIoPosition result;
    {
        GcBlocking blocked;
        std::lock_guard lock(mapping->mutex);
        result = mapping->transfer(offset, *slice, writing != 0);
    }
    return position(result.status, result.offset);
}

extern "C" int64_t lyraFsMapSync(Mapping* mapping) {
    GcNativeRoots roots(mapping);
    GcBlocking blocked;
    std::lock_guard lock(mapping->mutex);
    return mapping->sync();
}

extern "C" void lyraFsMapClose(Mapping* mapping) {
    GcNativeRoots roots(mapping);
    GcBlocking blocked;
    std::lock_guard lock(mapping->mutex);
    mapping->close();
}
