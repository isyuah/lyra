module;
#include <cstdlib>
#include <cstddef>
#include <filesystem>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

export module lyra.platform;

#ifdef _WIN32
namespace {

HANDLE acquirePublishGuard(const std::filesystem::path& output) {
    constexpr DWORD maxWaitMs = 200, maxBackoffMs = 16;
    const auto deadline = GetTickCount64() + maxWaitMs;
    DWORD backoff = 1;
    for (;;) {
        auto guard = CreateFileW(output.c_str(), DELETE | FILE_WRITE_DATA, FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (guard != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION) return guard;
        const auto now = GetTickCount64();
        if (now >= deadline) return INVALID_HANDLE_VALUE;
        Sleep(static_cast<DWORD>(std::min<ULONGLONG>(backoff, deadline - now)));
        backoff = std::min(backoff * 2, maxBackoffMs);
    }
}

}
#endif

export namespace lyra {

struct TargetDefinition {
    const char* name;
    const char* os;
    const char* arch;
    const char* environment;
    const char* endian;
    const char* pointerWidth;
    const char* triple;
    const char* clangTarget;
    const char* cpu;
    const char* releaseSuffix;
};

inline constexpr TargetDefinition supportedTargets[] = {
    {"windows-x64", "windows", "x86_64", "msvc", "little", "64", "x86_64-pc-windows-msvc", "--target=x86_64-w64-windows-gnu", "x86-64", "windows-x64.zip"},
    {"linux-x64", "linux", "x86_64", "gnu", "little", "64", "x86_64-pc-linux-gnu", "--target=x86_64-pc-linux-gnu", "x86-64", "ubuntu22.04-x86_64.tar.gz"},
    {"linux-arm64", "linux", "aarch64", "gnu", "little", "64", "aarch64-unknown-linux-gnu", "--target=aarch64-linux-gnu", "generic", "ubuntu22.04-aarch64.tar.gz"},
};

constexpr const TargetDefinition* findTarget(std::string_view name) {
    for (const auto& target : supportedTargets) if (target.name == name) return &target;
    return nullptr;
}

#ifdef _WIN32
inline constexpr auto& nativeTarget = supportedTargets[0];
#elif defined(__aarch64__)
inline constexpr auto& nativeTarget = supportedTargets[2];
#else
inline constexpr auto& nativeTarget = supportedTargets[1];
#endif
inline constexpr bool windows = std::string_view(nativeTarget.os) == "windows";
inline constexpr bool arm64 = std::string_view(nativeTarget.arch) == "aarch64";
inline constexpr auto nativeEntry = windows ? "wmain" : "main";
inline constexpr auto nativeTriple = nativeTarget.triple;
inline constexpr auto nativeClangTarget = nativeTarget.clangTarget;
inline constexpr auto nativePackageTarget = nativeTarget.name;
inline constexpr auto sdkReleaseSuffix = nativeTarget.releaseSuffix;
inline constexpr auto targetCpu = nativeTarget.cpu;
#if defined(__aarch64__)
inline constexpr auto linuxLinkEmulation = "aarch64linux";
inline constexpr auto linuxHeaderTriple = "aarch64-linux-gnu";
inline constexpr std::string_view linuxLoader = "/lib/ld-linux-aarch64.so.1";
#else
inline constexpr auto linuxLinkEmulation = "elf_x86_64";
inline constexpr auto linuxHeaderTriple = "x86_64-linux-gnu";
inline constexpr std::string_view linuxLoader = "/lib64/ld-linux-x86-64.so.2";
#endif

std::filesystem::path fromUtf8(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

std::string pathText(const std::filesystem::path& path) {
    auto text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

const std::filesystem::path& sdkRoot() {
    static const auto root = [] {
#ifdef _WIN32
        auto executable = fromUtf8(llvm::sys::fs::getMainExecutable(nullptr, nullptr));
#else
        auto executable = std::filesystem::path("/proc/self/exe");
#endif
        return std::filesystem::canonical(executable).parent_path().parent_path();
    }();
    return root;
}

enum class NativeSourceLanguage { C, Cxx };

std::optional<NativeSourceLanguage> nativeSourceLanguage(const std::filesystem::path& file) {
    auto extension = file.extension();
    if (extension == ".c") return NativeSourceLanguage::C;
    if (extension == ".cpp" || extension == ".cc" || extension == ".cxx") return NativeSourceLanguage::Cxx;
    return std::nullopt;
}

std::vector<std::string> nativeCompilerFlags(NativeSourceLanguage language, const std::filesystem::path& clangHeaders) {
    const auto& sdk = sdkRoot();
    auto target = sdk / "lib/lyra/target";
    auto targetHeaders = target / "include";
    bool cxx = language == NativeSourceLanguage::Cxx;
    std::vector<std::string> flags{"-x", cxx ? "c++" : "c", cxx ? "-std=c++23" : "-std=c17", nativeClangTarget, "-nostdinc"};
    if (cxx) {
        auto headers = target / "cxx/include";
        flags.insert(flags.end(), {"-isystem", pathText(headers)});
        if constexpr (!windows) flags.insert(flags.end(), {"-isystem", pathText(target / "cxx/include-target"), "-isystem", pathText(headers / "backward")});
    }
    flags.insert(flags.end(), {"-isystem", pathText(clangHeaders)});
    if constexpr (!windows) flags.insert(flags.end(), {"-isystem", pathText(targetHeaders / linuxHeaderTriple)});
    flags.insert(flags.end(), {"-isystem", pathText(targetHeaders), "-isystem", pathText(sdk / "include")});
    return flags;
}

std::filesystem::path executablePath(std::filesystem::path path) {
    if constexpr (windows) {
        if (!path.has_extension()) path += ".exe";
    }
    return path;
}

std::filesystem::path cacheOverride() {
#ifdef _WIN32
    auto length = GetEnvironmentVariableW(L"LYRA_CACHE", nullptr, 0);
    if (!length) return {};
    std::wstring value(length, L'\0');
    auto written = GetEnvironmentVariableW(L"LYRA_CACHE", value.data(), length);
    if (!written || written >= length) return {};
    value.resize(written);
    return value;
#else
    auto value = std::getenv("LYRA_CACHE");
    return value ? std::filesystem::path(value) : std::filesystem::path{};
#endif
}

std::optional<std::string> fileChangeStamp(const std::filesystem::path& file) {
#ifdef _WIN32
    auto handle = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return {};
    FILE_ID_INFO identity;
    FILE_BASIC_INFO times;
    FILE_STANDARD_INFO standard;
    wchar_t filesystem[16];
    auto ok = GetFileInformationByHandleEx(handle, FileIdInfo, &identity, sizeof(identity)) &&
        GetFileInformationByHandleEx(handle, FileBasicInfo, &times, sizeof(times)) &&
        GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard)) &&
        GetVolumeInformationByHandleW(handle, nullptr, 0, nullptr, nullptr, nullptr, filesystem, 16);
    CloseHandle(handle);
    if (!ok || (std::wstring_view(filesystem) != L"NTFS" && std::wstring_view(filesystem) != L"ReFS") || times.ChangeTime.QuadPart <= 0) return {};
    return llvm::toHex(llvm::ArrayRef(identity.FileId.Identifier), true) + ':' + std::to_string(identity.VolumeSerialNumber) + ':' +
        std::to_string(standard.EndOfFile.QuadPart) + ':' + std::to_string(times.ChangeTime.QuadPart) + ':' + std::to_string(times.LastWriteTime.QuadPart);
#else
    struct stat status;
    if (stat(file.c_str(), &status) != 0 || !S_ISREG(status.st_mode) || !status.st_ctim.tv_sec) return {};
    return std::to_string(status.st_dev) + ':' + std::to_string(status.st_ino) + ':' + std::to_string(status.st_size) + ':' +
        std::to_string(status.st_ctim.tv_sec) + ':' + std::to_string(status.st_ctim.tv_nsec) + ':' +
        std::to_string(status.st_mtim.tv_sec) + ':' + std::to_string(status.st_mtim.tv_nsec);
#endif
}

void publishExecutable(const std::filesystem::path& staged, const std::filesystem::path& output, [[maybe_unused]] bool replace = true) {
#ifdef _WIN32
    auto name = output;
    name.make_preferred();
    auto bytes = static_cast<DWORD>(name.native().size() * sizeof(wchar_t));
    auto size = static_cast<DWORD>(sizeof(FILE_RENAME_INFO)) + bytes;
    auto buffer = std::make_unique<std::byte[]>(size);
    auto* rename = ::new (buffer.get()) FILE_RENAME_INFO{};
    constexpr DWORD replaceExisting = 0x1, posixSemantics = 0x2;
    rename->Flags = replace ? replaceExisting | posixSemantics : 0;
    rename->FileNameLength = bytes;
    std::memcpy(buffer.get() + offsetof(FILE_RENAME_INFO, FileName), name.c_str(), bytes);
    auto handle = CreateFileW(staged.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        throw std::filesystem::filesystem_error("open staged executable", staged, std::error_code(GetLastError(), std::system_category()));
    auto tryRename = [&]() -> DWORD {
        return SetFileInformationByHandle(handle, FileRenameInfoEx, rename, size) ? ERROR_SUCCESS : GetLastError();
    };
    auto status = tryRename();
    if (replace && (status == ERROR_ACCESS_DENIED || status == ERROR_SHARING_VIOLATION)) {
        auto guard = acquirePublishGuard(name);
        if (guard != INVALID_HANDLE_VALUE) {
            status = tryRename();
            CloseHandle(guard);
        }
    }
    CloseHandle(handle);
    if (status == ERROR_ACCESS_DENIED || status == ERROR_SHARING_VIOLATION)
        throw std::filesystem::filesystem_error("无法替换可执行文件；若仍在运行，请先退出或指定另一输出路径", staged, output, std::error_code(status, std::system_category()));
    if (status != ERROR_SUCCESS)
        throw std::filesystem::filesystem_error("replace executable", staged, output, std::error_code(status, std::system_category()));
#else
    std::filesystem::rename(staged, output);
#endif
}

#ifdef _WIN32
std::wstring longWindowsPath(const std::filesystem::path& path) {
    auto name = std::filesystem::absolute(path).lexically_normal().make_preferred().native();
    if (name.size() < MAX_PATH - 12 || name.starts_with(L"\\\\?\\")) return name;
    if (name.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + name.substr(2);
    return L"\\\\?\\" + name;
}
#endif

bool linkLike(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(longWindowsPath(path).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    return std::filesystem::is_symlink(path);
#endif
}

enum class FileLockMode { Shared, Exclusive };

class FileLock {
public:
    FileLock(const std::filesystem::path& path, FileLockMode mode, bool create = true, bool wait = true) {
        if (create) std::filesystem::create_directories(path.parent_path());
        auto shared = mode == FileLockMode::Shared;
#ifdef _WIN32
        file = CreateFileW(longWindowsPath(path).c_str(), GENERIC_READ | (create || !shared ? GENERIC_WRITE : 0),
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, create ? OPEN_ALWAYS : OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            auto error = GetLastError();
            if (!create && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)) return;
            fail(path, error);
        }
        BY_HANDLE_FILE_INFORMATION info{};
        auto flags = (shared ? 0 : LOCKFILE_EXCLUSIVE_LOCK) | (wait ? 0 : LOCKFILE_FAIL_IMMEDIATELY);
        OVERLAPPED region{};
        if (GetFileInformationByHandle(file, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            if (LockFileEx(file, flags, 0, 1, 0, &region)) return;
            auto error = GetLastError();
            close();
            if (!wait && error == ERROR_LOCK_VIOLATION) return;
            fail(path, error);
        }
        close();
        fail(path, ERROR_ACCESS_DENIED);
#else
        file = ::open(path.c_str(), (create ? O_CREAT : 0) | (create || !shared ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (file < 0) {
            if (!create && errno == ENOENT) return;
            fail(path, errno);
        }
        auto operation = (shared ? LOCK_SH : LOCK_EX) | (wait ? 0 : LOCK_NB);
        for (;;) {
            if (::flock(file, operation) == 0) return;
            auto error = errno;
            if (error == EINTR) continue;
            close();
            if (!wait && error == EWOULDBLOCK) return;
            fail(path, error);
        }
#endif
    }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    ~FileLock() { close(); }

    bool acquired() const {
#ifdef _WIN32
        return file != INVALID_HANDLE_VALUE;
#else
        return file >= 0;
#endif
    }

private:
    [[noreturn]] static void fail(const std::filesystem::path& path, int error) {
        throw std::filesystem::filesystem_error("获取文件锁", path, std::error_code(error, std::system_category()));
    }
    void close() {
        if (!acquired()) return;
#ifdef _WIN32
        CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
#else
        ::close(file);
        file = -1;
#endif
    }
#ifdef _WIN32
    HANDLE file = INVALID_HANDLE_VALUE;
#else
    int file = -1;
#endif
};

class StagingDirectory {
public:
    explicit StagingDirectory(const std::filesystem::path& parent) {
        std::filesystem::create_directories(parent);
        llvm::SmallString<128> temporary;
        auto error = llvm::sys::fs::createUniqueDirectory(pathText(parent / ".lyra-tmp"), temporary);
        if (error) throw std::filesystem::filesystem_error("create temporary directory", parent, error);
        path = fromUtf8(temporary.str().str());
    }
    StagingDirectory(const StagingDirectory&) = delete;
    StagingDirectory& operator=(const StagingDirectory&) = delete;
    ~StagingDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::filesystem::path path;
};

}
