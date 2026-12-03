#include "text_io.h"
#include "byte_buffer.h"
#include "fs_glob.h"
#include "fs_native.h"
#include "locks.h"
#include "managed.h"
#include "strings.h"
#include "sigpipe.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <winternl.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/openat2.h>
#include <linux/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>
#endif

struct LyraIoText {
    int status;
    const void* value;
};

struct LyraIoBytes {
    int status;
    const void* value;
};

struct LyraIoFile {
    std::atomic_flag busy{};
    std::FILE* stream;
    bool writing;
    bool append;
};

struct LyraIoFileOpen {
    int status;
    LyraIoFile* file;
};

struct LyraFsDirectory {
    int status;
    int64_t count;
    const void** names;
    const uint8_t* kinds;
};

struct LyraFsTempFile {
    int status;
    const void* path;
    LyraIoFile* file;
};

struct FsTime { int64_t tv_sec, tv_nsec; };

struct LyraFsInfo {
    int status, kind;
    int64_t size;
    FsTime modified, accessed, changed, created;
    uint64_t device, file, links, mode, uid, gid;
    bool hasCreation;
    int64_t windowsAttributes = -1;
};

LyraIoText* lyraIoDecode(const char* data, std::size_t size, int status);

namespace {

using namespace lyraRuntime::fs;

enum class FileMode : int64_t { Read, Write, Append };

struct FileLease {
    explicit FileLease(LyraIoFile& file) : file(file), held(!file.busy.test_and_set(std::memory_order_acquire)) {}
    ~FileLease() { if (held) file.busy.clear(std::memory_order_release); }
    int access() const {
        if (!held) return fileBusy;
        if (!file.stream) return fileClosed;
        return 0;
    }
    int access(bool writing) const {
        if (auto status = access()) return status;
        return file.writing == writing ? 0 : fileInvalid;
    }
    LyraIoFile& file;
    bool held;
};

int systemStatus() { return errno ? errno : EIO; }

void* memory(void* value) {
    if (!value) { std::fputs("Lyra runtime: I/O buffer allocation failed\n", stderr); std::abort(); }
    return value;
}

std::FILE* openFile(const void* path, FileMode mode) {
    auto length = lyraStringLength(path);
    auto data = lyraStringBytes(path);
    if (std::memchr(data, '\0', length)) { errno = EINVAL; return nullptr; }
#ifdef _WIN32
    if (length == 0) { errno = ENOENT; return nullptr; }
    if (length > INT_MAX) { errno = EOVERFLOW; return nullptr; }
    auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(length), nullptr, 0);
    if (!count) { errno = EILSEQ; return nullptr; }
    auto name = static_cast<wchar_t*>(memory(std::malloc((static_cast<std::size_t>(count) + 1) * sizeof(wchar_t))));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(length), name, count);
    name[count] = L'\0';
    std::FILE* file;
    int error;
    {
        lyraRuntime::GcBlocking blocked;
        error = _wfopen_s(&file, name, mode == FileMode::Read ? L"rb" : mode == FileMode::Write ? L"wb" : L"ab");
    }
#else
    auto name = static_cast<char*>(memory(std::malloc(length + 1)));
    std::memcpy(name, data, length);
    name[length] = '\0';
    std::FILE* file;
    int error;
    {
        lyraRuntime::GcBlocking blocked;
        errno = 0;
        file = std::fopen(name, mode == FileMode::Read ? "rb" : mode == FileMode::Write ? "wb" : "ab");
        error = errno;
    }
#endif
    std::free(name);
    errno = error;
    return file;
}

template <typename Operation>
int streamOutput(Operation perform) {
    lyraRuntime::GcBlocking blocked;
    [[maybe_unused]] lyraRuntime::SuppressSigpipe signal;
    return perform();
}

int write(std::FILE* file, const void* content) {
    return streamOutput([&] {
        const auto length = lyraStringLength(content);
        errno = 0;
        const auto count = std::fwrite(lyraStringBytes(content), 1, length, file);
        return count < length || (errno && std::ferror(file)) ? systemStatus() : 0;
    });
}

int flushFile(std::FILE* file) {
    return streamOutput([&] {
        errno = 0;
        return std::fflush(file) ? systemStatus() : 0;
    });
}

int closeFile(std::FILE* file) {
    return streamOutput([&] {
        errno = 0;
        return std::fclose(file) ? systemStatus() : 0;
    });
}

struct ByteBuffer {
    char* data{};
    std::size_t length{}, capacity{};

    ~ByteBuffer() { std::free(data); }

    bool append(const char* bytes, std::size_t size, std::size_t limit = std::numeric_limits<std::size_t>::max()) {
        if (!size) return true;
        if (size > limit - length) return false;
        auto needed = length + size;
        if (needed > capacity) {
            auto growth = capacity > limit / 2 ? limit : capacity * 2;
            if (!capacity) growth = limit < 128 ? limit : 128;
            capacity = growth < needed ? needed : growth;
            data = static_cast<char*>(memory(std::realloc(data, capacity)));
        }
        std::memcpy(data + length, bytes, size);
        length = needed;
        return true;
    }
};

using Path = std::string_view;

Path pathView(const void* path) { return {lyraStringBytes(path), lyraStringLength(path)}; }
bool validPath(Path path) { return !path.empty() && path.find('\0') == Path::npos; }

#ifdef _WIN32
constexpr char pathSeparator = '\\';
bool separator(char byte) { return byte == '\\' || byte == '/'; }
char asciiLower(char byte) { return byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte - 'A' + 'a') : byte; }
bool drive(Path path) { return path.size() >= 2 && path[1] == ':' && asciiLower(path[0]) >= 'a' && asciiLower(path[0]) <= 'z'; }
#else
constexpr char pathSeparator = '/';
bool separator(char byte) { return byte == '/'; }
#endif

std::size_t skipSeparators(Path path, std::size_t start) {
    while (start < path.size() && separator(path[start])) ++start;
    return start;
}

std::size_t componentEnd(Path path, std::size_t start) {
    while (start < path.size() && !separator(path[start])) ++start;
    return start;
}

struct PathRoot { std::size_t name, first; bool rooted; };

PathRoot pathRoot(Path path) {
    std::size_t name = 0;
#ifdef _WIN32
    if (drive(path)) name = 2;
    else if (path.size() >= 3 && separator(path[0]) && separator(path[1]) && !separator(path[2])) {
        const auto server = componentEnd(path, 2);
        const auto share = skipSeparators(path, server);
        name = share == path.size() ? server : componentEnd(path, share);
        if (server == 3 && path[2] == '?' && name - share == 3 &&
            asciiLower(path[share]) == 'u' && asciiLower(path[share + 1]) == 'n' && asciiLower(path[share + 2]) == 'c') {
            const auto extendedServer = componentEnd(path, skipSeparators(path, name));
            name = componentEnd(path, skipSeparators(path, extendedServer));
        }
    }
#endif
    const auto first = skipSeparators(path, name);
    return {name, first, first != name || name > 2};
}

struct LexicalComponents {
    std::vector<Path> parts;
    bool trailingSeparator{};
};

LexicalComponents lexicalComponents(Path path, PathRoot root) {
    LexicalComponents result;
    for (auto start = root.first; start < path.size();) {
        const auto end = componentEnd(path, start);
        const auto part = path.substr(start, end - start);
        if (part == ".") {
            result.trailingSeparator = true;
        } else if (part == ".." && !result.parts.empty() && result.parts.back() != "..") {
            result.parts.pop_back();
            result.trailingSeparator = true;
        } else if (part != ".." || !root.rooted) {
            result.parts.push_back(part);
            result.trailingSeparator = end < path.size();
        }
        start = skipSeparators(path, end);
    }
    return result;
}

std::size_t filenameStart(Path path, std::size_t first) {
    auto start = path.size();
    while (start > first && !separator(path[start - 1])) --start;
    return start;
}

std::size_t extensionStart(Path path, std::size_t name) {
    const auto filename = path.substr(name);
    const auto dot = filename.rfind('.');
    if (dot == Path::npos || dot == 0 || filename == "..") return path.size();
    return name + dot;
}

enum class PathIndex : int64_t { PrefixEnd, RootEnd, FirstComponent, ParentEnd, NameStart, ExtensionStart };

bool appendPath(ByteBuffer& result, Path directory, Path name) {
    auto needsSeparator = !directory.empty() && !separator(directory.back());
#ifdef _WIN32
    if (directory.size() == 2 && drive(directory)) needsSeparator = false;
#endif
    return result.append(directory.data(), directory.size()) &&
        (!needsSeparator || result.append(&pathSeparator, 1)) && result.append(name.data(), name.size());
}

int nativePath(const void* value, ByteBuffer& buffer) {
    auto path = pathView(value);
    if (!validPath(path)) return fileInvalid;
    return buffer.append(path.data(), path.size()) && buffer.append("", 1) ? 0 : EOVERFLOW;
}

#ifdef _WIN32
wchar_t* widePath(const char* path) {
    auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, nullptr, 0);
    if (!count) return nullptr;
    auto* output = static_cast<wchar_t*>(memory(std::malloc(static_cast<std::size_t>(count) * sizeof(wchar_t))));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, output, count);
    return output;
}

std::string rootSpelling(Path prefix) {
    std::string spelling;
    for (std::size_t start = 0; start < prefix.size();) {
        const auto end = componentEnd(prefix, start);
        spelling.append(prefix.substr(start, end - start));
        if (end == prefix.size()) break;
        spelling.push_back(pathSeparator);
        start = skipSeparators(prefix, end);
    }
    return spelling;
}

bool sameRootName(Path left, Path right) {
    if (left.empty() || right.empty()) return left.empty() && right.empty();
    if (drive(left) || drive(right)) return drive(left) && drive(right) && asciiLower(left[0]) == asciiLower(right[0]);
    auto* first = widePath(rootSpelling(left).c_str());
    auto* second = widePath(rootSpelling(right).c_str());
    const auto equal = first && second && CompareStringOrdinal(first, -1, second, -1, TRUE) == CSTR_EQUAL;
    std::free(first);
    std::free(second);
    return equal;
}

HANDLE openAttributes(const char* path, bool follow, DWORD access) {
    auto* name = widePath(path);
    if (!name) return INVALID_HANDLE_VALUE;
    auto flags = FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT);
    auto handle = CreateFileW(name, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, flags, nullptr);
    const auto status = GetLastError();
    std::free(name);
    SetLastError(status);
    return handle;
}

int canonicalWindowsPath(const char* name, std::string& path) {
    const auto handle = openAttributes(name, true, 0);
    if (handle == INVALID_HANDLE_VALUE) return windowsStatus(GetLastError());
    std::wstring resolved(256, L'\0');
    int status = 0;
    auto flags = DWORD{VOLUME_NAME_DOS};
    for (;;) {
        const auto length = GetFinalPathNameByHandleW(handle, resolved.data(), static_cast<DWORD>(resolved.size()), flags);
        if (!length) {
            const auto error = GetLastError();
            if (error == ERROR_PATH_NOT_FOUND && flags == VOLUME_NAME_DOS) { flags = VOLUME_NAME_GUID; continue; }
            status = windowsStatus(error);
            break;
        }
        if (length < resolved.size()) { resolved.resize(length); break; }
        resolved.resize(length);
    }
    CloseHandle(handle);
    if (status) return status;
    std::wstring_view spelling = resolved;
    const auto verbatim = spelling.size() >= MAX_PATH || Path(name).starts_with(R"(\\?\)") ||
        spelling.ends_with(L' ') || spelling.ends_with(L'.') || spelling.find(L" \\") != spelling.npos || spelling.find(L".\\") != spelling.npos;
    if (!verbatim && flags == VOLUME_NAME_DOS) {
        if (spelling.starts_with(L"\\\\?\\UNC\\")) {
            resolved[6] = L'\\';
            spelling.remove_prefix(6);
        } else if (spelling.starts_with(L"\\\\?\\")) spelling.remove_prefix(4);
    }
    const auto length = static_cast<int>(spelling.size());
    const auto size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, spelling.data(), length, nullptr, 0, nullptr, nullptr);
    if (!size) return fileInvalidUtf8;
    path.resize(size);
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, spelling.data(), length, path.data(), size, nullptr, nullptr);
    return 0;
}

bool fileTime(int64_t seconds, int64_t nanos, FILETIME& time) {
    constexpr int64_t epochDelta = 11644473600;
    constexpr uint64_t ticksPerSecond = 10000000;
    constexpr uint64_t maximum = std::numeric_limits<int64_t>::max();
    if (seconds < -epochDelta || seconds > static_cast<int64_t>(maximum / ticksPerSecond) - epochDelta) return false;
    const auto ticks = static_cast<uint64_t>(seconds + epochDelta) * ticksPerSecond + static_cast<uint64_t>(nanos / 100);
    if (ticks > maximum) return false;
    time = {static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
    return true;
}

int setTimes(HANDLE file, int64_t accessSec, int64_t accessNs, int64_t modifySec, int64_t modifyNs) {
    FILETIME accessed{}, modified{};
    if ((accessNs >= 0 && !fileTime(accessSec, accessNs, accessed)) ||
        (modifyNs >= 0 && !fileTime(modifySec, modifyNs, modified))) return fileInvalid;
    return SetFileTime(file, nullptr, accessNs >= 0 ? &accessed : nullptr, modifyNs >= 0 ? &modified : nullptr)
        ? 0 : windowsStatus(GetLastError());
}
#else
timespec metadataTime(int64_t seconds, int64_t nanos) {
    return {seconds, nanos < 0 ? UTIME_OMIT : nanos};
}
#endif

void fileInfo(LyraFsInfo& result, const uv_stat_t& stat) {
    if (stat.st_size > std::numeric_limits<int64_t>::max()) { result.status = EOVERFLOW; return; }
    switch (stat.st_mode & S_IFMT) {
        case S_IFREG: result.kind = 1; break;
        case S_IFDIR: result.kind = 2; break;
        case S_IFLNK: result.kind = 3; break;
        default: result.kind = 4; break;
    }
    result.size = static_cast<int64_t>(stat.st_size);
    result.modified = {stat.st_mtim.tv_sec, stat.st_mtim.tv_nsec};
    result.accessed = {stat.st_atim.tv_sec, stat.st_atim.tv_nsec};
    result.changed = {stat.st_ctim.tv_sec, stat.st_ctim.tv_nsec};
    result.device = stat.st_dev;
    result.file = stat.st_ino;
    result.links = stat.st_nlink;
#ifdef _WIN32
    result.created = {stat.st_birthtim.tv_sec, stat.st_birthtim.tv_nsec};
    result.hasCreation = true;
#else
    result.mode = stat.st_mode & 07777;
    result.uid = stat.st_uid;
    result.gid = stat.st_gid;
#endif
}

#ifdef _WIN32
void windowsInfo(LyraFsInfo& result, HANDLE file) {
    FILE_BASIC_INFO info;
    if (GetFileInformationByHandleEx(file, FileBasicInfo, &info, sizeof(info)))
        result.windowsAttributes = info.FileAttributes;
}
#else
void linuxCreation(LyraFsInfo& result, int fd, const char* path, int flags) {
    struct statx extra{};
    if (syscall(SYS_statx, fd, path, flags, STATX_BTIME | STATX_INO | STATX_CTIME, &extra) == 0 &&
        (extra.stx_mask & (STATX_BTIME | STATX_INO | STATX_CTIME)) == (STATX_BTIME | STATX_INO | STATX_CTIME) &&
        extra.stx_ino == result.file && extra.stx_ctime.tv_sec == result.changed.tv_sec &&
        extra.stx_ctime.tv_nsec == result.changed.tv_nsec) {
        result.created = {extra.stx_btime.tv_sec, extra.stx_btime.tv_nsec};
        result.hasCreation = true;
    }
}
#endif

int removePath(const char* path) {
    FsRequest remove;
    return fsStatus(uv_fs_unlink(nullptr, &remove.request, path, nullptr));
}

int ensureDirectory(const char* path) {
    FsRequest info;
    auto status = uv_fs_stat(nullptr, &info.request, path, nullptr);
    if (status < 0) return fsStatus(status);
    return (info.request.statbuf.st_mode & S_IFMT) == S_IFDIR ? 0 : fsStatus(UV_ENOTDIR);
}

struct TempStream { int status; const void* path; std::FILE* stream; };

TempStream openTemp(Path directory, Path prefix) {
    if (!validPath(directory) || prefix.find_first_of("/\\:\0", 0, 4) != Path::npos) return {fileInvalid, nullptr, nullptr};
#ifdef _WIN32
    if (!lyraUtf8Valid(directory.data(), directory.size())) return {fileInvalidUtf8, nullptr, nullptr};
#endif
    ByteBuffer name;
    if (!appendPath(name, directory, prefix) || !name.append("XXXXXX", sizeof("XXXXXX"))) return {EOVERFLOW, nullptr, nullptr};
    FsRequest create;
    const auto descriptor = uv_fs_mkstemp(nullptr, &create.request, name.data, nullptr);
    if (descriptor < 0) return {fsStatus(descriptor), nullptr, nullptr};
    const auto path = uv_fs_get_path(&create.request);
    errno = 0;
#ifdef _WIN32
    auto* stream = _fdopen(descriptor, "wb");
#else
    auto* stream = fdopen(descriptor, "wb");
#endif
    if (!stream) {
        auto status = systemStatus();
        FsRequest close;
        uv_fs_close(nullptr, &close.request, descriptor, nullptr);
        removePath(path);
        return {status, nullptr, nullptr};
    }
    return {0, lyraStringFromBytes(path, std::strlen(path)), stream};
}

int readLine(std::FILE* stream, int64_t maximum, ByteBuffer& line) {
    if (maximum <= 0 || static_cast<uint64_t>(maximum) >= std::numeric_limits<std::size_t>::max())
        return fileInvalid;
    const auto limit = static_cast<std::size_t>(maximum);
    bool overflow = false;
    for (;;) {
        errno = 0;
        const auto next = std::fgetc(stream);
        if (next == EOF) {
            if (std::ferror(stream)) return systemStatus();
            if (overflow || line.length > limit) return fileLineTooLong;
            return line.length ? 0 : fileEof;
        }
        if (next == '\n') {
            if (line.length && line.data[line.length - 1] == '\r') --line.length;
            return overflow || line.length > limit ? fileLineTooLong : 0;
        }
        const auto byte = static_cast<char>(next);
        if (!overflow) overflow = !line.append(&byte, 1, limit + 1);
    }
}

uv_mutex_t& stdinMutex() {
    static uv_once_t initialized = UV_ONCE_INIT;
    static uv_mutex_t input;
    uv_once(&initialized, [] { lyraRuntime::initMutex(input); });
    return input;
}

int readAll(const void* path, ByteBuffer& data) {
    lyraRuntime::GcNativeRoots roots(path);
    lyraRuntime::GcBlocking blocked;
    if (!validPath(pathView(path))) return fileInvalid;
    auto file = openFile(path, FileMode::Read);
    if (!file) return systemStatus();
    char buffer[8192];
    int status = 0;
    errno = 0;
    while (auto count = std::fread(buffer, 1, sizeof(buffer), file)) {
        if (!data.append(buffer, count)) { status = EOVERFLOW; break; }
        if (std::ferror(file)) break;
        errno = 0;
    }
    if (!status && std::ferror(file)) status = systemStatus();
    auto closed = closeFile(file);
    return status ? status : closed;
}

int writeAll(const void* path, const void* content) {
    lyraRuntime::GcNativeRoots roots(path, content);
    lyraRuntime::GcBlocking blocked;
    if (!validPath(pathView(path))) return fileInvalid;
    auto file = openFile(path, FileMode::Write);
    if (!file) return systemStatus();
    auto status = write(file, content);
    auto closed = closeFile(file);
    return status ? status : closed;
}

LyraIoBytes* bytes(const char* data, std::size_t size, int status) {
    const auto* value = status ? nullptr : lyraStringFromBytes(data, size);
    lyraRuntime::GcNativeRoots roots(value);
    auto out = lyraGcAllocTyped<LyraIoBytes, offsetof(LyraIoBytes, value)>();
    *out = {status, value};
    return out;
}

LyraIoFile* wrapFile(std::FILE* stream, bool writing, bool append = false) {
    return ::new (lyraGcAllocTyped<LyraIoFile>()) LyraIoFile{{}, stream, writing, append};
}

}

LyraIoText* lyraIoDecode(const char* data, std::size_t size, int status) {
    if (status == 0 && !lyraUtf8Valid(data, size)) status = EILSEQ;
    auto value = lyraStringFromBytes(data, status == 0 ? size : 0);
    auto out = lyraGcAllocTyped<LyraIoText, offsetof(LyraIoText, value)>();
    out->status = status;
    out->value = value;
    return out;
}

int64_t lyraIoTextStatus(const LyraIoText* result) { return result->status; }
uint8_t lyraIoInvalidUtf8(int64_t status) { return status == EILSEQ; }
const void* lyraIoTextValue(const LyraIoText* result) { return result->value; }

LyraIoText* lyraIoReadLine(int64_t maximum) {
    ByteBuffer line;
    int status;
    {
        lyraRuntime::GcBlocking blocked;
        lyraRuntime::Lock lock(stdinMutex());
        status = readLine(stdin, maximum, line);
    }
    return lyraIoDecode(line.data, line.length, status);
}

LyraIoText* lyraIoReadFile(const void* path) {
    ByteBuffer data;
    auto status = readAll(path, data);
    return lyraIoDecode(data.data, data.length, status);
}

int64_t lyraIoWriteFile(const void* path, const void* content) { return writeAll(path, content); }
int64_t lyraIoWriteBytes(const void* path, const void* content) { return writeAll(path, content); }

LyraIoBytes* lyraIoReadBytes(const void* path) {
    ByteBuffer data;
    auto status = readAll(path, data);
    return bytes(data.data, data.length, status);
}

int64_t lyraIoBytesStatus(const LyraIoBytes* result) { return result->status; }
const void* lyraIoBytesValue(const LyraIoBytes* result) { return result->value; }

LyraIoFileOpen* lyraIoFileOpen(const void* path, int64_t mode) {
    auto operation = static_cast<FileMode>(mode);
    const auto valid = validPath(pathView(path));
    auto stream = valid ? openFile(path, operation) : nullptr;
    auto status = stream ? 0 : valid ? systemStatus() : fileInvalid;
    auto result = lyraGcAllocTyped<LyraIoFileOpen, offsetof(LyraIoFileOpen, file)>();
    *result = {status, stream ? wrapFile(stream, operation != FileMode::Read, operation == FileMode::Append) : nullptr};
    return result;
}

int64_t lyraIoFileOpenStatus(const LyraIoFileOpen* result) { return result->status; }
LyraIoFile* lyraIoFileOpened(const LyraIoFileOpen* result) { return result->file; }

extern "C" LyraIoFileOpen* lyraIoFileOpenBytes(const void* path, int64_t mode) {
    return lyraIoFileOpen(path, mode);
}

LyraIoBytes* lyraIoFileRead(LyraIoFile* file, int64_t maximum) {
    FileLease lease(*file);
    if (auto status = lease.access(false)) return bytes(nullptr, 0, status);
    if (maximum <= 0) return bytes(nullptr, 0, fileInvalid);
    char buffer[65536];
    auto limit = maximum < static_cast<int64_t>(sizeof(buffer)) ? static_cast<std::size_t>(maximum) : sizeof(buffer);
    lyraRuntime::GcNativeRoots roots(file);
    int status;
    std::size_t count;
    {
        lyraRuntime::GcBlocking blocked;
        errno = 0;
        count = std::fread(buffer, 1, limit, file->stream);
        status = std::ferror(file->stream) ? systemStatus() : count ? 0 : fileEof;
    }
    return bytes(buffer, count, status);
}

extern "C" LyraIoBytes* lyraIoViewSnapshot(const LyraByteSlice* view) {
    lyraRuntime::GcNativeRoots roots(view);
    lyraRuntime::BufferLease storage(*view, false);
    if (!storage) return bytes(nullptr, 0, fileBusy);
    return bytes(storage.data(), view->size, 0);
}

extern "C" int64_t lyraIoViewGet(const LyraByteSlice* view, int64_t index) {
    const auto item = LyraByteSlice{view->buffer, view->bytes, view->start + static_cast<std::size_t>(index), 1, view->borrow};
    lyraRuntime::BufferLease storage(item, false);
    if (!storage) return fileBusy;
    return static_cast<unsigned char>(*storage.data());
}

extern "C" int64_t lyraIoViewFind(const LyraByteSlice* view, uint8_t value) {
    lyraRuntime::BufferLease storage(*view, false);
    if (!storage) return fileBusy;
    const auto* found = static_cast<const char*>(std::memchr(storage.data(), value, view->size));
    return found ? found - storage.data() : -1;
}

extern "C" int64_t lyraIoViewSet(const LyraByteSlice* view, int64_t index, uint8_t value) {
    auto item = LyraByteSlice{view->buffer, nullptr, view->start + static_cast<std::size_t>(index), 1, view->borrow};
    lyraRuntime::BufferLease storage(item, true);
    if (!storage) return fileBusy;
    *storage.writableData() = static_cast<char>(value);
    return 0;
}

extern "C" int64_t lyraIoViewFill(const LyraByteSlice* view, uint8_t value) {
    lyraRuntime::BufferLease storage(*view, true);
    if (!storage) return fileBusy;
    std::memset(storage.writableData(), value, view->size);
    return 0;
}

extern "C" ByteBuffer* lyraIoGrowingCreate(int64_t capacity) {
    auto* buffer = ::new (lyraGcAllocTyped<ByteBuffer>()) ByteBuffer{};
    lyraRuntime::GcNativeRoots roots(buffer);
    if (capacity) {
        buffer->data = static_cast<char*>(memory(std::malloc(static_cast<std::size_t>(capacity))));
        buffer->capacity = static_cast<std::size_t>(capacity);
    }
    lyraGcFinalizeUnordered(buffer, [](void* object, void*) { static_cast<ByteBuffer*>(object)->~ByteBuffer(); });
    return buffer;
}

extern "C" int64_t lyraIoGrowingWrite(ByteBuffer* buffer, const LyraByteSlice* slice, int64_t limit) {
    lyraRuntime::BufferLease storage(*slice, false);
    if (!storage) return fileBusy;
    const auto maximum = static_cast<std::size_t>(limit);
    const auto count = std::min(slice->size, maximum - buffer->length);
    if (slice->size && !count) return fileLimitExceeded;
    buffer->append(storage.data(), count, maximum);
    return static_cast<int64_t>(count);
}

extern "C" int64_t lyraIoGrowingSize(const ByteBuffer* buffer) { return static_cast<int64_t>(buffer->length); }
extern "C" void lyraIoGrowingClear(ByteBuffer* buffer) { buffer->length = 0; }
extern "C" const void* lyraIoGrowingSnapshot(const ByteBuffer* buffer) {
    lyraRuntime::GcNativeRoots roots(buffer);
    return lyraStringFromBytes(buffer->data, buffer->length);
}

extern "C" int64_t lyraIoViewCopy(const LyraByteSlice* destination, const LyraByteSlice* source) {
    lyraRuntime::GcNativeRoots roots(destination, source);
    if (!source->size) return 0;
    lyraRuntime::BufferLease input(*source, false);
    if (!input) return fileBusy;
    lyraRuntime::BufferLease output(*destination, true);
    if (!output) return fileBusy;
    std::memcpy(output.writableData(), input.data(), source->size);
    return 0;
}

extern "C" LyraIoPosition* lyraIoFileReadInto(LyraIoFile* file, const LyraByteSlice* view) {
    FileLease lease(*file);
    if (auto status = lease.access(false)) return position(status);
    if (!view->size) return position(0);
    lyraRuntime::GcNativeRoots roots(file, view);
    lyraRuntime::BufferLease storage(*view, true);
    if (!storage) return position(fileBusy);
    int status;
    std::size_t count;
    {
        lyraRuntime::GcBlocking blocked;
        errno = 0;
        count = std::fread(storage.writableData(), 1, view->size, file->stream);
        status = std::ferror(file->stream) ? systemStatus() : std::feof(file->stream) ? fileEof : 0;
    }
    return position(status, count);
}

extern "C" LyraIoPosition* lyraIoReadStdin(const LyraByteSlice* view) {
    if (!view->size) return position(0);
    lyraRuntime::GcNativeRoots roots(view);
    lyraRuntime::BufferLease storage(*view, true);
    if (!storage) return position(fileBusy);
    int status;
    std::size_t count;
    {
        lyraRuntime::GcBlocking blocked;
        lyraRuntime::Lock lock(stdinMutex());
        errno = 0;
        count = std::fread(storage.writableData(), 1, view->size, stdin);
        status = std::ferror(stdin) ? systemStatus() : std::feof(stdin) ? fileEof : 0;
    }
    return position(status, count);
}

extern "C" LyraIoPosition* lyraIoFileWriteSome(LyraIoFile* file, const LyraByteSlice* view) {
    FileLease lease(*file);
    if (auto status = lease.access(true)) return position(status);
    if (!view->size) return position(0);
    lyraRuntime::GcNativeRoots roots(file, view);
    lyraRuntime::BufferLease storage(*view, false);
    if (!storage) return position(fileBusy);
    std::size_t count;
    auto status = streamOutput([&] {
        errno = 0;
        count = std::fwrite(storage.data(), 1, view->size, file->stream);
        return std::ferror(file->stream) || count == 0 ? systemStatus() : 0;
    });
    return position(status, count);
}

extern "C" LyraIoPosition* lyraIoWriteStandard(const LyraByteSlice* view, uint8_t errorStream) {
    if (!view->size) return position(0);
    lyraRuntime::GcNativeRoots roots(view);
    lyraRuntime::BufferLease storage(*view, false);
    if (!storage) return position(fileBusy);
    auto* stream = errorStream ? stderr : stdout;
    std::size_t count;
    const auto status = streamOutput([&] {
        errno = 0;
        count = std::fwrite(storage.data(), 1, view->size, stream);
        return std::ferror(stream) || count == 0 ? systemStatus() : 0;
    });
    return position(status, count);
}

extern "C" int64_t lyraIoFlushStandard(uint8_t errorStream) { return flushFile(errorStream ? stderr : stdout); }

namespace {

int descriptor(std::FILE* stream) {
#ifdef _WIN32
    return _fileno(stream);
#else
    return fileno(stream);
#endif
}

LyraIoPosition* transferAt(LyraIoFile* file, int64_t offset, const LyraByteSlice* view, bool writing) {
    FileLease lease(*file);
    if (auto status = lease.access(writing)) return position(status);
    if (offset < 0 || (writing && file->append)) return position(fileInvalid);
    if (!view->size) return position(0);
    lyraRuntime::GcNativeRoots roots(file, view);
    lyraRuntime::BufferLease storage(*view, !writing);
    if (!storage) return position(fileBusy);
    if (writing) {
        if (auto status = flushFile(file->stream)) return position(status);
    }
    auto* data = writing ? const_cast<char*>(storage.data()) : storage.writableData();
    const auto size = static_cast<unsigned int>(std::min(view->size, static_cast<std::size_t>(INT_MAX)));
    auto buffer = uv_buf_init(data, size);
    int count;
    {
        lyraRuntime::GcBlocking blocked;
        FsRequest request;
        const auto fd = descriptor(file->stream);
        count = writing ? uv_fs_write(nullptr, &request.request, fd, &buffer, 1, offset, nullptr)
                        : uv_fs_read(nullptr, &request.request, fd, &buffer, 1, offset, nullptr);
    }
    if (count < 0) return position(metadataStatus(count));
    if (count == 0) return position(writing ? EIO : fileEof);
    return position(0, count);
}

}

extern "C" LyraIoPosition* lyraIoFileReadAt(LyraIoFile* file, int64_t offset, const LyraByteSlice* view) {
    return transferAt(file, offset, view, false);
}

extern "C" LyraIoPosition* lyraIoFileWriteAt(LyraIoFile* file, int64_t offset, const LyraByteSlice* view) {
    return transferAt(file, offset, view, true);
}

extern "C" LyraIoText* lyraIoFileReadLine(LyraIoFile* file, int64_t maximum) {
    FileLease lease(*file);
    if (auto status = lease.access(false)) return lyraIoDecode(nullptr, 0, status);
    lyraRuntime::GcNativeRoots roots(file);
    ByteBuffer line;
    int status;
    { lyraRuntime::GcBlocking blocked; status = readLine(file->stream, maximum, line); }
    return lyraIoDecode(line.data, line.length, status);
}

extern "C" LyraIoPosition* lyraIoFileSeek(LyraIoFile* file, int64_t offset, int64_t origin) {
    FileLease lease(*file);
    if (auto status = lease.access()) return position(status);
    const auto from = origin == 0 ? SEEK_SET : origin == 1 ? SEEK_CUR : SEEK_END;
    int64_t current{};
    const auto status = streamOutput([&] {
        errno = 0;
#ifdef _WIN32
        if (_fseeki64(file->stream, offset, from) != 0) return systemStatus();
        current = _ftelli64(file->stream);
#else
        static_assert(sizeof(off_t) >= sizeof(int64_t));
        if (fseeko(file->stream, offset, from) != 0) return systemStatus();
        current = ftello(file->stream);
#endif
        return current < 0 ? systemStatus() : 0;
    });
    return position(status, current);
}

extern "C" int64_t lyraIoPositionStatus(const LyraIoPosition* result) { return result->status; }
extern "C" int64_t lyraIoPositionValue(const LyraIoPosition* result) { return result->offset; }

int64_t lyraIoFileWrite(LyraIoFile* file, const void* content) {
    FileLease lease(*file);
    auto status = lease.access(true);
    return status ? status : write(file->stream, content);
}

int64_t lyraIoFileFlush(LyraIoFile* file) {
    FileLease lease(*file);
    if (auto status = lease.access(true)) return status;
    return flushFile(file->stream);
}

extern "C" int64_t lyraIoFileSync(LyraIoFile* file) {
    FileLease lease(*file);
    if (auto status = lease.access(true)) return status;
    lyraRuntime::GcNativeRoots roots(file);
    if (auto status = flushFile(file->stream)) return status;
    lyraRuntime::GcBlocking blocked;
    FsRequest request;
    return metadataStatus(uv_fs_fsync(nullptr, &request.request, descriptor(file->stream), nullptr));
}

int64_t lyraIoFileClose(LyraIoFile* file) {
    FileLease lease(*file);
    if (!lease.held) return fileBusy;
    auto stream = file->stream;
    file->stream = nullptr;
    return stream ? closeFile(stream) : 0;
}

extern "C" const void* lyraFsPathJoin(const void* base, const void* segment) {
    const auto directory = pathView(base);
    const auto name = pathView(segment);
    if (name.empty()) return base;
    if (directory.empty()) return segment;
    const auto root = pathRoot(name);
    ByteBuffer result;
#ifdef _WIN32
    const auto parent = pathRoot(directory);
    if (root.name && (root.rooted || parent.name != root.name || asciiLower(directory[0]) != asciiLower(name[0])))
        return segment;
    if (root.rooted) {
        if (!parent.name) return segment;
        if (!result.append(directory.data(), parent.name) || !result.append(name.data(), name.size())) std::abort();
        return lyraStringFromBytes(result.data, result.length);
    }
#else
    if (root.rooted) return segment;
#endif
    if (root.name == name.size()) return base;
    if (!appendPath(result, directory, Path{name.data() + root.name, name.size() - root.name})) std::abort();
    return lyraStringFromBytes(result.data, result.length);
}

namespace {

LyraFsDirectory* listDirectory(const void* path, bool requireUtf8) {
    auto* result = lyraGcAllocTyped<LyraFsDirectory, offsetof(LyraFsDirectory, names)>();
    *result = {};
    lyraRuntime::GcNativeRoots roots(result);
    const auto source = pathView(path);
    if (!validPath(source)) { result->status = fileInvalid; return result; }
    ByteBuffer name;
    if (!name.append(source.data(), source.size()) || !name.append("", 1)) { result->status = EOVERFLOW; return result; }
    FsRequest scan;
    int count;
    {
        lyraRuntime::GcBlocking blocked;
        count = uv_fs_scandir(nullptr, &scan.request, name.data, 0, nullptr);
    }
    if (count < 0) { result->status = fsStatus(count); return result; }
    if (count == 0) return result;
    result->names = lyraGcAllocRefs<const void*>(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index) {
        uv_dirent_t entry;
        if (const auto status = uv_fs_scandir_next(&scan.request, &entry); status < 0) {
            result->status = status == UV_EOF ? EIO : fsStatus(status);
            return result;
        }
        const auto length = std::strlen(entry.name);
        if (requireUtf8 && !lyraUtf8Valid(entry.name, length)) { result->status = fileInvalidUtf8; return result; }
        const auto item = lyraStringFromBytes(entry.name, length);
        lyraRuntime::gcWrite(result->names + index);
        result->names[index] = item;
    }
    result->count = count;
    return result;
}

}

extern "C" LyraFsDirectory* lyraFsListDir(const void* path) { return listDirectory(path, true); }
extern "C" LyraFsDirectory* lyraFsListDirBytes(const void* path) { return listDirectory(path, false); }

extern "C" int64_t lyraFsDirStatus(const LyraFsDirectory* directory) { return directory->status; }
extern "C" int64_t lyraFsDirCount(const LyraFsDirectory* directory) { return directory->count; }
extern "C" const void* lyraFsDirName(const LyraFsDirectory* directory, int64_t index) { return directory->names[index]; }
extern "C" const void* lyraFsDirNameBytes(const LyraFsDirectory* directory, int64_t index) { return directory->names[index]; }

struct LyraFsDiskSpace {
    int status{};
    uint64_t total{}, free{}, available{};
};

extern "C" const LyraFsDiskSpace* lyraFsDiskSpace(const void* path) {
    auto sample = [&]() -> LyraFsDiskSpace {
        ByteBuffer name;
        if (auto status = nativePath(path, name)) return {.status = status};
        uint64_t unit, total, free, available;
        {
            lyraRuntime::GcBlocking blocked;
#ifdef _WIN32
            FsRequest request;
            if (auto status = uv_fs_statfs(nullptr, &request.request, name.data, nullptr); status < 0)
                return {.status = metadataStatus(status)};
            const auto& info = *static_cast<const uv_statfs_t*>(request.request.ptr);
            unit = info.f_bsize;
#else
            struct statvfs info;
            if (statvfs(name.data, &info) < 0) return {.status = metadataStatus(uv_translate_sys_error(errno))};
            unit = info.f_frsize;
#endif
            total = info.f_blocks;
            free = info.f_bfree;
            available = info.f_bavail;
        }
        if (!unit || std::max({total, free, available}) > UINT64_MAX / unit) return {.status = EOVERFLOW};
        return {0, total * unit, free * unit, available * unit};
    }();
    auto* result = lyraGcAllocTyped<LyraFsDiskSpace>();
    *result = sample;
    return result;
}

extern "C" int64_t lyraFsDiskSpaceStatus(const LyraFsDiskSpace* sample) { return sample->status; }
extern "C" uint64_t lyraFsDiskSpaceTotal(const LyraFsDiskSpace* sample) { return sample->total; }
extern "C" uint64_t lyraFsDiskSpaceFree(const LyraFsDiskSpace* sample) { return sample->free; }
extern "C" uint64_t lyraFsDiskSpaceAvailable(const LyraFsDiskSpace* sample) { return sample->available; }

extern "C" const void* lyraFsJoinBytes(const void* joined, const void* part) { return lyraFsPathJoin(joined, part); }

extern "C" int64_t lyraFsPathIndex(const void* value, int64_t index) {
    const auto path = pathView(value);
    const auto root = pathRoot(path);
    switch (static_cast<PathIndex>(index)) {
        case PathIndex::PrefixEnd: return root.name;
        case PathIndex::RootEnd: return root.rooted ? root.first : 0;
        case PathIndex::FirstComponent: return root.first;
        case PathIndex::ParentEnd: {
            auto end = filenameStart(path, root.first);
            while (end > root.first && separator(path[end - 1])) --end;
            return end;
        }
        case PathIndex::NameStart: return filenameStart(path, root.first);
        case PathIndex::ExtensionStart: return extensionStart(path, filenameStart(path, root.first));
    }
    std::abort();
}

extern "C" int64_t lyraFsPathComponentStart(const void* value, int64_t after) {
    return skipSeparators(pathView(value), after);
}

extern "C" int64_t lyraFsPathComponentEnd(const void* value, int64_t start) {
    return componentEnd(pathView(value), start);
}

extern "C" int64_t lyraFsPathNameStatus(const void* value) {
    const auto name = pathView(value);
    if (!validPath(name) || name == "." || name == ".." || componentEnd(name, 0) != name.size())
        return fileInvalid;
#ifdef _WIN32
    if (name.find(':') != Path::npos) return fileInvalid;
    if (!lyraUtf8Valid(name.data(), name.size())) return fileInvalidUtf8;
#endif
    return 0;
}

extern "C" const void* lyraFsPathNormalize(const void* value) {
    const auto path = pathView(value);
    const auto root = pathRoot(path);
    const auto [parts, trailingSeparator] = lexicalComponents(path, root);
    std::string normalized(path.substr(0, root.name));
#ifdef _WIN32
    std::replace(normalized.begin(), normalized.end(), '/', pathSeparator);
#endif
    if (root.first != root.name) normalized.push_back(pathSeparator);
    for (auto part = parts.begin(); part != parts.end(); ++part) {
        if (part != parts.begin()) normalized.push_back(pathSeparator);
        normalized.append(*part);
    }
    if (trailingSeparator && !parts.empty() && parts.back() != "..") normalized.push_back(pathSeparator);
    if (normalized.empty()) normalized = ".";
#ifdef _WIN32
    // A filename followed by an alternate stream can look like a drive prefix at the start.
    if (root.first == 0 && drive(normalized)) normalized.insert(0, ".\\");
#endif
    return lyraStringFromBytes(normalized.data(), normalized.size());
}

extern "C" LyraIoBytes* lyraFsPathRelative(const void* targetValue, const void* baseValue) {
    const auto target = pathView(targetValue), base = pathView(baseValue);
    const auto targetRoot = pathRoot(target), baseRoot = pathRoot(base);
    if (targetRoot.rooted != baseRoot.rooted) return bytes(nullptr, 0, fileInvalid);
#ifdef _WIN32
    if (!sameRootName(target.substr(0, targetRoot.name), base.substr(0, baseRoot.name)))
        return bytes(nullptr, 0, fileInvalid);
#endif
    const auto targetParts = lexicalComponents(target, targetRoot);
    const auto baseParts = lexicalComponents(base, baseRoot);
    const auto [targetTail, baseTail] = std::mismatch(targetParts.parts.begin(), targetParts.parts.end(),
        baseParts.parts.begin(), baseParts.parts.end());
    std::string relative;
    const auto append = [&](Path part) {
        if (!relative.empty()) relative.push_back(pathSeparator);
        relative.append(part);
    };
    for (auto part = baseTail; part != baseParts.parts.end(); ++part) {
        if (*part == "..") return bytes(nullptr, 0, fileInvalid);
        append("..");
    }
    for (auto part = targetTail; part != targetParts.parts.end(); ++part) append(*part);
    if (relative.empty()) relative = ".";
#ifdef _WIN32
    if (drive(relative)) relative.insert(0, ".\\");
#endif
    return bytes(relative.data(), relative.size(), 0);
}

extern "C" LyraIoBytes* lyraFsPathCanonicalize(const void* path) {
    ByteBuffer name;
    if (auto status = nativePath(path, name)) return bytes(nullptr, 0, status);
#ifdef _WIN32
    std::string resolved;
    int status;
    {
        lyraRuntime::GcBlocking blocked;
        status = canonicalWindowsPath(name.data, resolved);
    }
    return bytes(resolved.data(), resolved.size(), status);
#else
    FsRequest request;
    int status;
    {
        lyraRuntime::GcBlocking blocked;
        status = uv_fs_realpath(nullptr, &request.request, name.data, nullptr);
    }
    if (status < 0) return bytes(nullptr, 0, metadataStatus(status));
    const auto* resolved = static_cast<const char*>(uv_fs_get_ptr(&request.request));
    return bytes(resolved, std::strlen(resolved), 0);
#endif
}

extern "C" uint8_t lyraFsPathAbsolute(const void* value) {
    const auto root = pathRoot(pathView(value));
#ifdef _WIN32
    return root.name != 0 && root.rooted;
#else
    return root.rooted;
#endif
}

extern "C" int64_t lyraFsMkdirAll(const void* path) {
    const auto source = pathView(path);
    if (!validPath(source)) return fileInvalid;
    ByteBuffer name;
    if (!name.append(source.data(), source.size()) || !name.append("", 1)) return EOVERFLOW;
    auto begin = pathRoot(source).first;
    if (begin == source.size()) return ensureDirectory(name.data);
    while (begin < source.size()) {
        const auto end = componentEnd(source, begin);
        const auto next = name.data[end];
        name.data[end] = '\0';
        FsRequest create;
        const auto status = uv_fs_mkdir(nullptr, &create.request, name.data, 0777, nullptr);
        if (status < 0) {
            if (status != UV_EEXIST) return fsStatus(status);
            if (const auto exists = ensureDirectory(name.data)) return exists;
        }
        name.data[end] = next;
        begin = skipSeparators(source, end);
    }
    return 0;
}

extern "C" int64_t lyraFsRemoveFile(const void* path) {
    const auto source = pathView(path);
    if (!validPath(source)) return fileInvalid;
    ByteBuffer name;
    if (!name.append(source.data(), source.size()) || !name.append("", 1)) return EOVERFLOW;
    return removePath(name.data);
}

extern "C" LyraFsInfo* lyraFsStat(const void* path, uint8_t follow) {
    auto* result = static_cast<LyraFsInfo*>(lyraGcAllocAtomic(sizeof(LyraFsInfo)));
    *result = {};
    lyraRuntime::GcNativeRoots roots(result);
    ByteBuffer name;
    if (auto status = nativePath(path, name)) { result->status = status; return result; }
    lyraRuntime::GcBlocking blocked;
    FsRequest info;
    auto status = follow ? uv_fs_stat(nullptr, &info.request, name.data, nullptr) : uv_fs_lstat(nullptr, &info.request, name.data, nullptr);
    if (status == UV_ENOENT || status == UV_ENOTDIR) return result;
    if (status < 0) { result->status = metadataStatus(status); return result; }
    fileInfo(*result, info.request.statbuf);
#ifdef _WIN32
    auto file = openAttributes(name.data, follow != 0, FILE_READ_ATTRIBUTES);
    if (file != INVALID_HANDLE_VALUE) {
        windowsInfo(*result, file);
        CloseHandle(file);
    }
#else
    linuxCreation(*result, AT_FDCWD, name.data, follow ? 0 : AT_SYMLINK_NOFOLLOW);
#endif
    return result;
}

extern "C" LyraFsInfo* lyraFsFileStat(LyraIoFile* file) {
    lyraRuntime::GcNativeRoots input(file);
    auto* result = static_cast<LyraFsInfo*>(lyraGcAllocAtomic(sizeof(LyraFsInfo)));
    *result = {};
    lyraRuntime::GcNativeRoots roots(result);
    FileLease lease(*file);
    if (auto status = lease.access()) { result->status = status; return result; }
    lyraRuntime::GcBlocking blocked;
    FsRequest request;
    auto fd = descriptor(file->stream);
    auto status = uv_fs_fstat(nullptr, &request.request, fd, nullptr);
    if (status < 0) { result->status = metadataStatus(status); return result; }
    fileInfo(*result, request.request.statbuf);
#ifdef _WIN32
    windowsInfo(*result, reinterpret_cast<HANDLE>(_get_osfhandle(fd)));
#else
    linuxCreation(*result, fd, "", AT_EMPTY_PATH);
#endif
    return result;
}

extern "C" int64_t lyraFsInfoStatus(const LyraFsInfo* info) { return info->status; }
extern "C" int64_t lyraFsInfoKind(const LyraFsInfo* info) { return info->kind; }
extern "C" int64_t lyraFsInfoSize(const LyraFsInfo* info) { return info->size; }
extern "C" int64_t lyraFsInfoModifiedSeconds(const LyraFsInfo* info) { return info->modified.tv_sec; }
extern "C" int64_t lyraFsInfoModifiedNanosecond(const LyraFsInfo* info) { return info->modified.tv_nsec; }
extern "C" int64_t lyraFsInfoAccessedSeconds(const LyraFsInfo* info) { return info->accessed.tv_sec; }
extern "C" int64_t lyraFsInfoAccessedNanosecond(const LyraFsInfo* info) { return info->accessed.tv_nsec; }
extern "C" int64_t lyraFsInfoChangedSeconds(const LyraFsInfo* info) { return info->changed.tv_sec; }
extern "C" int64_t lyraFsInfoChangedNanosecond(const LyraFsInfo* info) { return info->changed.tv_nsec; }
extern "C" uint8_t lyraFsInfoHasCreation(const LyraFsInfo* info) { return info->hasCreation; }
extern "C" int64_t lyraFsInfoCreatedSeconds(const LyraFsInfo* info) { return info->created.tv_sec; }
extern "C" int64_t lyraFsInfoCreatedNanosecond(const LyraFsInfo* info) { return info->created.tv_nsec; }
extern "C" uint64_t lyraFsInfoDevice(const LyraFsInfo* info) { return info->device; }
extern "C" uint64_t lyraFsInfoFile(const LyraFsInfo* info) { return info->file; }
extern "C" uint64_t lyraFsInfoLinks(const LyraFsInfo* info) { return info->links; }
extern "C" uint64_t lyraFsInfoMode(const LyraFsInfo* info) { return info->mode; }
extern "C" uint64_t lyraFsInfoUid(const LyraFsInfo* info) { return info->uid; }
extern "C" uint64_t lyraFsInfoGid(const LyraFsInfo* info) { return info->gid; }
extern "C" int64_t lyraFsInfoWindowsAttributes(const LyraFsInfo* info) { return info->windowsAttributes; }

extern "C" LyraIoBytes* lyraFsReadlink(const void* path) {
    ByteBuffer name;
    if (auto status = nativePath(path, name)) return bytes(nullptr, 0, status);
    FsRequest request;
    int status;
    {
        lyraRuntime::GcBlocking blocked;
        status = uv_fs_readlink(nullptr, &request.request, name.data, nullptr);
    }
    if (status < 0) return bytes(nullptr, 0, metadataStatus(status));
    const auto* target = static_cast<const char*>(request.request.ptr);
    return bytes(target, std::strlen(target), 0);
}

extern "C" int64_t lyraFsSymlink(const void* target, const void* path, uint8_t directory) {
    ByteBuffer targetName, linkName;
    if (auto status = nativePath(target, targetName)) return status;
    if (auto status = nativePath(path, linkName)) return status;
    lyraRuntime::GcBlocking blocked;
#ifdef _WIN32
    auto* targetWide = widePath(targetName.data);
    auto* linkWide = widePath(linkName.data);
    int status = fileInvalidUtf8;
    if (targetWide && linkWide) {
        const DWORD flags = directory ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
        if (CreateSymbolicLinkW(linkWide, targetWide, flags | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
            status = 0;
        } else {
            auto error = GetLastError();
            if (error == ERROR_INVALID_PARAMETER) {
                error = CreateSymbolicLinkW(linkWide, targetWide, flags) ? ERROR_SUCCESS : GetLastError();
            }
            status = windowsStatus(error);
        }
    }
    std::free(targetWide);
    std::free(linkWide);
    return status;
#else
    (void) directory;
    return ::symlink(targetName.data, linkName.data) == 0 ? 0 : metadataStatus(-systemStatus());
#endif
}

extern "C" int64_t lyraFsLink(const void* existing, const void* path) {
    ByteBuffer source, target;
    if (auto status = nativePath(existing, source)) return status;
    if (auto status = nativePath(path, target)) return status;
    lyraRuntime::GcBlocking blocked;
    FsRequest request;
    return metadataStatus(uv_fs_link(nullptr, &request.request, source.data, target.data, nullptr));
}

extern "C" int64_t lyraFsChmod(const void* path, uint64_t mode, uint8_t follow) {
    ByteBuffer name;
    if (auto status = nativePath(path, name)) return status;
    if (mode > 07777) return fileInvalid;
#ifdef _WIN32
    (void) follow;
    return fileUnsupported;
#else
    lyraRuntime::GcBlocking blocked;
    return fchmodat(AT_FDCWD, name.data, static_cast<mode_t>(mode), follow ? 0 : AT_SYMLINK_NOFOLLOW) == 0
        ? 0 : metadataStatus(-systemStatus());
#endif
}

extern "C" int64_t lyraFsChown(const void* path, int64_t uid, int64_t gid, uint8_t follow) {
    ByteBuffer name;
    if (auto status = nativePath(path, name)) return status;
#ifdef _WIN32
    (void) uid; (void) gid; (void) follow;
    return fileUnsupported;
#else
    if (uid < -1 || uid >= std::numeric_limits<uid_t>::max() ||
        gid < -1 || gid >= std::numeric_limits<gid_t>::max()) return fileInvalid;
    lyraRuntime::GcBlocking blocked;
    return fchownat(AT_FDCWD, name.data, static_cast<uid_t>(uid), static_cast<gid_t>(gid), follow ? 0 : AT_SYMLINK_NOFOLLOW) == 0
        ? 0 : metadataStatus(-systemStatus());
#endif
}

extern "C" int64_t lyraFsUtimes(const void* path, int64_t accessSec, int64_t accessNs,
    int64_t modifySec, int64_t modifyNs, uint8_t follow) {
    ByteBuffer name;
    if (auto status = nativePath(path, name)) return status;
    if (accessNs < -1 || accessNs >= 1000000000 || modifyNs < -1 || modifyNs >= 1000000000) return fileInvalid;
    lyraRuntime::GcBlocking blocked;
#ifdef _WIN32
    auto file = openAttributes(name.data, follow != 0, FILE_WRITE_ATTRIBUTES);
    if (file == INVALID_HANDLE_VALUE) return windowsStatus(GetLastError());
    auto status = setTimes(file, accessSec, accessNs, modifySec, modifyNs);
    CloseHandle(file);
    return status;
#else
    const timespec times[] = {metadataTime(accessSec, accessNs), metadataTime(modifySec, modifyNs)};
    return utimensat(AT_FDCWD, name.data, times, follow ? 0 : AT_SYMLINK_NOFOLLOW) == 0 ? 0 : metadataStatus(-systemStatus());
#endif
}

extern "C" int64_t lyraFsSetWindowsAttributes(const void* path, uint64_t attributes, uint8_t follow) {
    ByteBuffer name;
    if (auto status = nativePath(path, name)) return status;
#ifdef _WIN32
    constexpr DWORD settable = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
        FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
    if (attributes > std::numeric_limits<DWORD>::max()) return fileInvalid;
    lyraRuntime::GcBlocking blocked;
    auto file = openAttributes(name.data, follow != 0, FILE_WRITE_ATTRIBUTES);
    if (file == INVALID_HANDLE_VALUE) return windowsStatus(GetLastError());
    FILE_BASIC_INFO info{};
    info.FileAttributes = static_cast<DWORD>(attributes) & settable;
    if (info.FileAttributes == 0) info.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    const auto status = SetFileInformationByHandle(file, FileBasicInfo, &info, sizeof(info)) ? 0 : windowsStatus(GetLastError());
    CloseHandle(file);
    return status;
#else
    (void) attributes; (void) follow;
    return fileUnsupported;
#endif
}

namespace {

bool relativeFilePath(Path path, bool allowRoot = false) {
    if (allowRoot && path == ".") return true;
    if (!validPath(path) || path.find_first_of("\\:") != Path::npos) return false;
    while (true) {
        const auto slash = path.find('/');
        const auto part = path.substr(0, slash);
        if (part.empty() || part == "." || part == "..") return false;
        if (slash == Path::npos) return true;
        path.remove_prefix(slash + 1);
    }
}

int rootedPaths(const void* root, const void* relative, bool allowRoot, ByteBuffer& base, ByteBuffer& name) {
    if (!relativeFilePath(pathView(relative), allowRoot)) return fileInvalid;
    if (auto status = nativePath(root, base)) return status;
    if (auto status = nativePath(relative, name)) return status;
    // A trailing separator must not turn a symbolic-link root into its referent.
    const auto input = pathView(root);
    const auto first = pathRoot(input).first;
    auto end = input.size();
    while (end > first && separator(input[end - 1])) --end;
    base.data[end] = '\0';
    return 0;
}

enum class RootedMode { Read, Create, Directory, Metadata };
struct RootedChild { std::string name; uint8_t kind; };

#ifdef _WIN32
struct RootedHandle {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~RootedHandle() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    HANDLE release() { return std::exchange(handle, INVALID_HANDLE_VALUE); }
};

bool plainEntry(HANDLE entry, bool directory) {
    FILE_BASIC_INFO info;
    if (!GetFileInformationByHandleEx(entry, FileBasicInfo, &info, sizeof(info))) return false;
    const auto flags = info.FileAttributes;
    return (flags & FILE_ATTRIBUTE_REPARSE_POINT) == 0 && ((flags & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory;
}

DWORD rootedAccess(RootedMode mode) {
    const auto access = mode == RootedMode::Create ? FILE_GENERIC_WRITE : mode == RootedMode::Read ? FILE_GENERIC_READ :
        mode == RootedMode::Directory ? FILE_LIST_DIRECTORY : 0;
    return access |
        FILE_READ_ATTRIBUTES | SYNCHRONIZE;
}

int openRelative(const RootedHandle& anchor, const char* relative, RootedMode mode, RootedHandle& opened) {
    const bool create = mode == RootedMode::Create;
    const bool directory = mode == RootedMode::Directory;
    const bool regular = mode == RootedMode::Read || create;
    auto* wide = widePath(relative);
    if (!wide) return fileInvalidUtf8;
    std::wstring path(wide);
    std::free(wide);
    if (path.size() > USHRT_MAX / sizeof(wchar_t)) return fileInvalid;
    std::replace(path.begin(), path.end(), L'/', L'\\');
    const auto length = static_cast<USHORT>(path.size() * sizeof(wchar_t));
    UNICODE_STRING name{length, length, path.data()};
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE, anchor.handle, nullptr);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto ntCreateFile = reinterpret_cast<decltype(&NtCreateFile)>(GetProcAddress(ntdll, "NtCreateFile"));
    const auto dosStatus = reinterpret_cast<decltype(&RtlNtStatusToDosError)>(GetProcAddress(ntdll, "RtlNtStatusToDosError"));
    if (!ntCreateFile || !dosStatus) return fileUnsupported;
    IO_STATUS_BLOCK result{};
    const auto flags = (regular ? FILE_NON_DIRECTORY_FILE : (directory ? FILE_DIRECTORY_FILE : 0)) |
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT;
    const auto sharing = regular ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const auto nativeStatus = ntCreateFile(&opened.handle, rootedAccess(mode), &attributes, &result, nullptr, FILE_ATTRIBUTE_NORMAL,
        sharing, create ? FILE_CREATE : FILE_OPEN, flags, nullptr, 0);
    if (nativeStatus < 0) return windowsStatus(dosStatus(nativeStatus));
    if ((regular || directory) && !plainEntry(opened.handle, directory)) return fileInvalid;
    return GetFileType(opened.handle) == FILE_TYPE_DISK ? 0 : fileInvalid;
}

int openRooted(const char* root, const char* relative, RootedMode mode, RootedHandle& opened) {
    const bool atRoot = std::strcmp(relative, ".") == 0;
    RootedHandle anchor{openAttributes(root, false, FILE_READ_ATTRIBUTES | FILE_TRAVERSE | (atRoot ? rootedAccess(mode) : 0))};
    if (anchor.handle == INVALID_HANDLE_VALUE) return windowsStatus(GetLastError());
    if (!plainEntry(anchor.handle, true)) return fileInvalid;
    if (atRoot) { opened.handle = anchor.release(); return 0; }
    return openRelative(anchor, relative, mode, opened);
}

uint8_t rootedKind(DWORD attributes, DWORD tag) {
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT ? 3 : 4;
    return attributes & FILE_ATTRIBUTE_DIRECTORY ? 2 : 1;
}

int rootedChildren(RootedHandle& opened, std::vector<RootedChild>& children) {
    alignas(FILE_FULL_DIR_INFO) char buffer[32768];
    auto infoClass = FileFullDirectoryRestartInfo;
    while (GetFileInformationByHandleEx(opened.handle, infoClass, buffer, sizeof(buffer))) {
        const char* current = buffer;
        for (;;) {
            const auto& entry = *reinterpret_cast<const FILE_FULL_DIR_INFO*>(current);
            const auto length = static_cast<int>(entry.FileNameLength / sizeof(wchar_t));
            const std::wstring_view filename(entry.FileName, length);
            if (filename != L"." && filename != L"..") {
                auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, filename.data(), length, nullptr, 0, nullptr, nullptr);
                if (!count) return fileInvalidUtf8;
                std::string name(static_cast<std::size_t>(count), '\0');
                if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, filename.data(), length, name.data(), count, nullptr, nullptr))
                    return fileInvalidUtf8;
                children.push_back({std::move(name), rootedKind(entry.FileAttributes, entry.EaSize)});
            }
            if (!entry.NextEntryOffset) break;
            current += entry.NextEntryOffset;
        }
        infoClass = FileFullDirectoryInfo;
    }
    const auto status = GetLastError();
    return status == ERROR_NO_MORE_FILES ? 0 : windowsStatus(status);
}

FsTime rootedTime(LARGE_INTEGER ticks) {
    if (ticks.QuadPart == 0) return {0, -1};
    constexpr int64_t resolution = 10000000;
    constexpr int64_t unixEpoch = 11644473600;
    return {ticks.QuadPart / resolution - unixEpoch, ticks.QuadPart % resolution * 100};
}

int rootedInfo(RootedHandle& opened, LyraFsInfo& info) {
    FILE_BASIC_INFO basic;
    FILE_STANDARD_INFO standard;
    if (!GetFileInformationByHandleEx(opened.handle, FileBasicInfo, &basic, sizeof(basic)) ||
        !GetFileInformationByHandleEx(opened.handle, FileStandardInfo, &standard, sizeof(standard)))
        return windowsStatus(GetLastError());
    DWORD tag = 0;
    if (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        FILE_ATTRIBUTE_TAG_INFO reparse;
        if (!GetFileInformationByHandleEx(opened.handle, FileAttributeTagInfo, &reparse, sizeof(reparse)))
            return windowsStatus(GetLastError());
        tag = reparse.ReparseTag;
    }
    info.kind = rootedKind(basic.FileAttributes, tag);
    info.size = standard.EndOfFile.QuadPart;
    info.windowsAttributes = basic.FileAttributes;
    info.links = standard.NumberOfLinks;
    info.modified = rootedTime(basic.LastWriteTime);
    info.changed = rootedTime(basic.ChangeTime);
    info.accessed = rootedTime(basic.LastAccessTime);
    info.created = rootedTime(basic.CreationTime);
    info.hasCreation = basic.CreationTime.QuadPart != 0;
    BY_HANDLE_FILE_INFORMATION identity;
    if (GetFileInformationByHandle(opened.handle, &identity)) {
        info.device = identity.dwVolumeSerialNumber;
        info.file = (static_cast<uint64_t>(identity.nFileIndexHigh) << 32) | identity.nFileIndexLow;
    }
    return 0;
}
#else
struct RootedHandle {
    int handle = -1;
    ~RootedHandle() { if (handle >= 0) close(handle); }
    int release() { return std::exchange(handle, -1); }
};

int rootedStatus(int status) {
    if (status == ELOOP) return fileInvalid;
    if (status == ENOSYS) return fileUnsupported;
    return metadataStatus(-status);
}

int openRooted(const char* root, const char* relative, RootedMode mode, RootedHandle& opened) {
    RootedHandle anchor{open(root, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (anchor.handle < 0) return errno == ENOTDIR ? fileInvalid : rootedStatus(systemStatus());
    int flags = O_CLOEXEC;
    switch (mode) {
        case RootedMode::Read: flags |= O_RDONLY | O_NONBLOCK; break;
        case RootedMode::Create: flags |= O_WRONLY | O_CREAT | O_EXCL | O_NONBLOCK; break;
        case RootedMode::Directory: flags |= O_RDONLY | O_DIRECTORY; break;
        case RootedMode::Metadata: flags |= O_PATH | O_NOFOLLOW; break;
    }
    const open_how how{
        .flags = static_cast<uint64_t>(flags),
        .mode = mode == RootedMode::Create ? 0666U : 0U,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS,
    };
    opened.handle = static_cast<int>(syscall(SYS_openat2, anchor.handle, relative, &how, sizeof(how)));
    if (opened.handle < 0) return rootedStatus(systemStatus());
    if (mode == RootedMode::Read || mode == RootedMode::Create) {
        struct stat info;
        if (fstat(opened.handle, &info) != 0) return rootedStatus(systemStatus());
        if (!S_ISREG(info.st_mode)) return fileInvalid;
    }
    return 0;
}

int rootedChildren(RootedHandle& opened, std::vector<RootedChild>& children) {
    auto* directory = fdopendir(opened.handle);
    if (!directory) return rootedStatus(systemStatus());
    opened.release();
    int status = 0;
    for (;;) {
        errno = 0;
        const auto* entry = readdir(directory);
        if (!entry) { if (errno) status = rootedStatus(errno); break; }
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") continue;
        uint8_t kind;
        switch (entry->d_type) {
            case DT_UNKNOWN: kind = 0; break;
            case DT_REG: kind = 1; break;
            case DT_DIR: kind = 2; break;
            case DT_LNK: kind = 3; break;
            default: kind = 4; break;
        }
        children.push_back({std::string(name), kind});
    }
    if (closedir(directory) && !status) status = rootedStatus(systemStatus());
    return status;
}

int rootedInfo(RootedHandle& opened, LyraFsInfo& info) {
    FsRequest request;
    const auto status = uv_fs_fstat(nullptr, &request.request, opened.handle, nullptr);
    if (status < 0) return metadataStatus(status);
    fileInfo(info, request.request.statbuf);
    linuxCreation(info, opened.handle, "", AT_EMPTY_PATH);
    return info.status;
}
#endif

int openGlobRoot(const char* root, RootedHandle& anchor) {
#ifdef _WIN32
    anchor.handle = openAttributes(root, true, rootedAccess(RootedMode::Directory) | FILE_TRAVERSE);
    if (anchor.handle == INVALID_HANDLE_VALUE) return windowsStatus(GetLastError());
    return plainEntry(anchor.handle, true) ? 0 : fileInvalid;
#else
    anchor.handle = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    return anchor.handle >= 0 ? 0 : rootedStatus(errno);
#endif
}

int globChildren(RootedHandle& anchor, std::string& relative, std::vector<RootedChild>& children) {
    RootedHandle directory;
#ifdef _WIN32
    if (relative.empty()) return rootedChildren(anchor, children);
    if (auto status = openRelative(anchor, relative.c_str(), RootedMode::Directory, directory)) return status;
#else
    if (relative.empty()) {
        directory.handle = fcntl(anchor.handle, F_DUPFD_CLOEXEC, 0);
        if (directory.handle < 0) return rootedStatus(errno);
    } else {
        // Directory enumeration stays anchored even if a queued component is replaced by a link.
        auto parent = anchor.handle;
        for (size_t start = 0; start < relative.size();) {
            const auto end = relative.find('/', start);
            if (end != std::string::npos) relative[end] = '\0';
            const auto fd = openat(parent, relative.data() + start, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            const auto status = errno;
            if (end != std::string::npos) relative[end] = '/';
            if (fd < 0) return rootedStatus(status);
            RootedHandle previous{std::exchange(directory.handle, fd)};
            if (end == std::string::npos) break;
            parent = fd;
            start = end + 1;
        }
    }
#endif
    return rootedChildren(directory, children);
}

int collectGlob(const char* root, const GlobPattern& pattern, std::vector<std::string>& matches) {
    struct Entry { std::string relative; std::vector<size_t> positions; };
    std::vector<Entry> pending{{{}, pattern.start()}};
    std::vector<size_t> next;
    std::vector<RootedChild> children;
    lyraRuntime::GcBlocking blocked;
    RootedHandle anchor;
    if (auto status = openGlobRoot(root, anchor)) return status;
    while (!pending.empty()) {
        auto entry = std::move(pending.back());
        pending.pop_back();
        children.clear();
        if (auto status = globChildren(anchor, entry.relative, children)) {
            if (!entry.relative.empty() && (status == fileNotFound || status == fsStatus(UV_ENOTDIR) || status == fileInvalid)) continue;
            return status;
        }
        for (const auto& child : children) {
            const auto matched = pattern.advance(entry.positions, child.name, next);
            const auto descend = !next.empty() && (child.kind == 2 || child.kind == 0);
            if (!matched && !descend) continue;
            auto relative = entry.relative;
            if (!relative.empty()) relative.push_back(pathSeparator);
            relative += child.name;
            if (matched) matches.push_back(relative);
            if (descend) pending.push_back({std::move(relative), next});
        }
    }
    return 0;
}

}

extern "C" LyraFsDirectory* lyraFsGlob(const void* root, const void* expression, uint8_t includeHidden) {
    const std::string base(pathView(root));
    GlobPattern pattern(includeHidden != 0);
    lyraRuntime::GcNativeRoots input(expression);
    auto* result = lyraGcAllocTyped<LyraFsDirectory, offsetof(LyraFsDirectory, names)>();
    *result = {};
    lyraRuntime::GcNativeRoots roots(result);
    if (!validPath(base) || !pattern.parse(pathView(expression))) {
        result->status = fileInvalid;
        return result;
    }
    std::vector<std::string> matches;
    result->status = collectGlob(base.c_str(), pattern, matches);
    if (result->status || matches.empty()) return result;
    std::ranges::sort(matches);
    result->count = static_cast<int64_t>(matches.size());
    result->names = lyraGcAllocRefs<const void*>(matches.size());
    for (size_t index = 0; index < matches.size(); ++index) {
        const auto& match = matches[index];
        const auto* value = lyraStringFromBytes(match.data(), match.size());
        lyraRuntime::gcWrite(result->names + index);
        result->names[index] = value;
    }
    return result;
}

extern "C" int64_t lyraFsMkdir(const void* path) {
    ByteBuffer name;
    if (auto status = nativePath(path, name)) return status;
    FsRequest request;
    return fsStatus(uv_fs_mkdir(nullptr, &request.request, name.data, 0777, nullptr));
}

extern "C" LyraIoFileOpen* lyraFsOpenRooted(const void* root, const void* relative, uint8_t create) {
    auto* result = lyraGcAllocTyped<LyraIoFileOpen, offsetof(LyraIoFileOpen, file)>();
    *result = {};
    lyraRuntime::GcNativeRoots roots(result, root, relative);
    ByteBuffer base, name;
    if (auto status = rootedPaths(root, relative, false, base, name)) { result->status = status; return result; }
    std::FILE* stream = nullptr;
    {
        lyraRuntime::GcBlocking blocked;
        RootedHandle opened;
        result->status = openRooted(base.data, name.data, create ? RootedMode::Create : RootedMode::Read, opened);
        if (result->status) return result;
#ifdef _WIN32
        auto fd = _open_osfhandle(reinterpret_cast<intptr_t>(opened.handle), _O_BINARY | (create ? _O_WRONLY : _O_RDONLY));
        if (fd < 0) { result->status = systemStatus(); return result; }
        opened.release();
        stream = _fdopen(fd, create ? "wb" : "rb");
        if (!stream) { result->status = systemStatus(); _close(fd); }
#else
        stream = fdopen(opened.handle, create ? "wb" : "rb");
        if (stream) opened.release();
        else result->status = systemStatus();
#endif
    }
    if (stream) result->file = wrapFile(stream, create != 0);
    return result;
}

extern "C" uint8_t lyraFsRelativePathValid(const void* relative, uint8_t allowRoot) {
    return relativeFilePath(pathView(relative), allowRoot != 0);
}

extern "C" LyraFsInfo* lyraFsStatRooted(const void* root, const void* relative) {
    auto* result = ::new (lyraGcAllocAtomic(sizeof(LyraFsInfo))) LyraFsInfo{};
    lyraRuntime::GcNativeRoots roots(result, root, relative);
    ByteBuffer base, name;
    if (auto status = rootedPaths(root, relative, true, base, name)) { result->status = status; return result; }
    lyraRuntime::GcBlocking blocked;
    RootedHandle opened;
    auto status = openRooted(base.data, name.data, RootedMode::Metadata, opened);
    if (status == fileNotFound || status == ENOTDIR) return result;
    result->status = status ? status : rootedInfo(opened, *result);
    return result;
}

extern "C" LyraFsDirectory* lyraFsListDirRooted(const void* root, const void* relative) {
    auto* result = lyraGcAllocTyped<LyraFsDirectory, offsetof(LyraFsDirectory, names), offsetof(LyraFsDirectory, kinds)>();
    *result = {};
    lyraRuntime::GcNativeRoots roots(result, root, relative);
    ByteBuffer base, name;
    if (auto status = rootedPaths(root, relative, true, base, name)) { result->status = status; return result; }
    std::vector<RootedChild> children;
    {
        lyraRuntime::GcBlocking blocked;
        RootedHandle opened;
        auto status = openRooted(base.data, name.data, RootedMode::Directory, opened);
        result->status = status ? status : rootedChildren(opened, children);
    }
    if (result->status || children.empty()) return result;
    result->names = lyraGcAllocRefs<const void*>(children.size());
    auto* kinds = static_cast<uint8_t*>(lyraGcAllocAtomic(children.size()));
    lyraRuntime::gcWrite(result);
    result->kinds = kinds;
    for (std::size_t index = 0; index < children.size(); ++index) {
        const auto& child = children[index];
        const auto* value = lyraStringFromBytes(child.name.data(), child.name.size());
        lyraRuntime::gcWrite(result->names + index);
        result->names[index] = value;
        kinds[index] = child.kind;
    }
    result->count = children.size();
    return result;
}

extern "C" int64_t lyraFsDirEntryKind(const LyraFsDirectory* directory, int64_t index) { return directory->kinds[index]; }

extern "C" int64_t lyraFsRename(const void* from, const void* to, uint8_t replace) {
    ByteBuffer source, target;
    if (auto status = nativePath(from, source)) return status;
    if (auto status = nativePath(to, target)) return status;
    if (replace) {
        FsRequest rename;
        return fsStatus(uv_fs_rename(nullptr, &rename.request, source.data, target.data, nullptr));
    }
#ifdef _WIN32
    auto* sourceName = widePath(source.data);
    auto* targetName = widePath(target.data);
    int status = fileInvalid;
    if (sourceName && targetName) status = MoveFileExW(sourceName, targetName, 0) ? 0 : fsStatus(uv_translate_sys_error(GetLastError()));
    std::free(sourceName);
    std::free(targetName);
    return status;
#else
    return syscall(SYS_renameat2, AT_FDCWD, source.data, AT_FDCWD, target.data, RENAME_NOREPLACE) == 0 ? 0 : systemStatus();
#endif
}

extern "C" int64_t lyraFsCopy(const void* from, const void* to, uint8_t replace) {
    ByteBuffer source, target;
    if (auto status = nativePath(from, source)) return status;
    if (auto status = nativePath(to, target)) return status;
    FsRequest copy;
    return fsStatus(uv_fs_copyfile(nullptr, &copy.request, source.data, target.data, replace ? 0 : UV_FS_COPYFILE_EXCL, nullptr));
}

extern "C" int64_t lyraFsRemoveDir(const void* path) {
    ByteBuffer name;
    if (auto status = nativePath(path, name)) return status;
    FsRequest remove;
    return fsStatus(uv_fs_rmdir(nullptr, &remove.request, name.data, nullptr));
}

extern "C" int64_t lyraFsRemoveFileBytes(const void* path) { return lyraFsRemoveFile(path); }
extern "C" int64_t lyraFsRemoveDirBytes(const void* path) { return lyraFsRemoveDir(path); }

extern "C" LyraIoBytes* lyraFsMkdtemp(const void* directory, const void* prefix) {
    const auto parent = pathView(directory);
    const auto stem = pathView(prefix);
    if (!validPath(parent) || stem.find_first_of("/\\:\0", 0, 4) != Path::npos) return bytes(nullptr, 0, fileInvalid);
    ByteBuffer name;
    if (!appendPath(name, parent, stem) || !name.append("XXXXXX", sizeof("XXXXXX"))) return bytes(nullptr, 0, EOVERFLOW);
    FsRequest request;
    int status;
    {
        lyraRuntime::GcBlocking blocked;
        status = uv_fs_mkdtemp(nullptr, &request.request, name.data, nullptr);
    }
    if (status < 0) return bytes(nullptr, 0, metadataStatus(status));
    const auto* path = uv_fs_get_path(&request.request);
    return bytes(path, std::strlen(path), 0);
}

extern "C" LyraIoBytes* lyraFsCwd() {
    char buffer[4096];
    std::size_t size = sizeof(buffer);
    auto status = uv_cwd(buffer, &size);
    if (status == UV_ENOBUFS) {
        auto* large = static_cast<char*>(memory(std::malloc(size)));
        status = uv_cwd(large, &size);
        auto* result = bytes(large, status == 0 ? size : 0, fsStatus(status));
        std::free(large);
        return result;
    }
    return bytes(buffer, status == 0 ? size : 0, fsStatus(status));
}

extern "C" LyraFsTempFile* lyraFsCreateTempFile(const void* directory, const void* prefix) {
    const auto temp = openTemp(pathView(directory), pathView(prefix));
    auto* result = lyraGcAllocTyped<LyraFsTempFile, offsetof(LyraFsTempFile, path), offsetof(LyraFsTempFile, file)>();
    *result = {temp.status, temp.path, temp.stream ? wrapFile(temp.stream, true) : nullptr};
    return result;
}

extern "C" int64_t lyraFsTempStatus(const LyraFsTempFile* temp) { return temp->status; }
extern "C" const void* lyraFsTempPath(const LyraFsTempFile* temp) { return temp->path; }
extern "C" LyraIoFile* lyraFsTempHandle(const LyraFsTempFile* temp) { return temp->file; }

extern "C" int64_t lyraFsAtomicWrite(const void* path, const void* content) {
    const auto target = pathView(path);
    if (!validPath(target) || separator(target.back())) return fileInvalid;
    const auto root = pathRoot(target);
    auto parentEnd = target.size();
    while (parentEnd > root.first && !separator(target[parentEnd - 1])) --parentEnd;
    if (root.first == target.size()) return fileInvalid;
    const auto temporary = openTemp(parentEnd ? Path{target.data(), parentEnd} : Path{"."}, ".lyra-");
    if (temporary.status) return temporary.status;
    ByteBuffer sourceName, targetName;
    const auto source = pathView(temporary.path);
    if (!sourceName.append(source.data(), source.size()) || !sourceName.append("", 1) ||
        !targetName.append(target.data(), target.size()) || !targetName.append("", 1)) std::abort();
    auto status = write(temporary.stream, content);
    const auto closed = closeFile(temporary.stream);
    if (!status) status = closed;
    if (!status) {
        FsRequest replace;
        status = fsStatus(uv_fs_rename(nullptr, &replace.request, sourceName.data, targetName.data, nullptr));
    }
    if (status) removePath(sourceName.data);
    return status;
}

int64_t lyraIoWriteError(const void* content) {
    if (auto status = write(stderr, content)) return status;
    return flushFile(stderr);
}
