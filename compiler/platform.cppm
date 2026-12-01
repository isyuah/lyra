module;
#include <cstdlib>
#include <filesystem>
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

#ifdef _WIN32
inline constexpr bool windows = true;
inline constexpr auto nativeTriple = "x86_64-pc-windows-msvc";
inline constexpr auto nativeClangTarget = "--target=x86_64-w64-windows-gnu";
inline constexpr auto nativePackageTarget = "windows-x64";
inline constexpr auto sdkReleaseSuffix = "windows-x64.zip";
inline constexpr auto nativeEntry = "wmain";
inline constexpr auto targetCpu = "x86-64";
#else
inline constexpr bool windows = false;
inline constexpr auto nativeEntry = "main";
#if defined(__aarch64__)
inline constexpr auto nativeTriple = "aarch64-unknown-linux-gnu";
inline constexpr auto nativeClangTarget = "--target=aarch64-linux-gnu";
inline constexpr auto nativePackageTarget = "linux-arm64";
inline constexpr auto sdkReleaseSuffix = "ubuntu22.04-aarch64.tar.gz";
inline constexpr auto targetCpu = "generic";
#else
inline constexpr auto nativeTriple = "x86_64-pc-linux-gnu";
inline constexpr auto nativeClangTarget = "--target=x86_64-pc-linux-gnu";
inline constexpr auto nativePackageTarget = "linux-x64";
inline constexpr auto sdkReleaseSuffix = "ubuntu22.04-x86_64.tar.gz";
inline constexpr auto targetCpu = "x86-64";
#endif
#endif
#if defined(__aarch64__)
inline constexpr bool arm64 = true;
inline constexpr auto linuxLinkEmulation = "aarch64linux";
inline constexpr auto linuxHeaderTriple = "aarch64-linux-gnu";
inline constexpr std::string_view linuxLoader = "/lib/ld-linux-aarch64.so.1";
#else
inline constexpr bool arm64 = false;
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
