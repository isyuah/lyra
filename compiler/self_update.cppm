module;
#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include "semver.hpp"

#ifdef _WIN32
#include <windows.h>
#endif

export module lyra.self_update;
import lyra.platform;
import lyra.source;

namespace lyra {
namespace {
namespace fs = std::filesystem;
namespace json = llvm::json;

constexpr auto usage = "lyra self-update [--check] [--prerelease]";

struct Installer {
    std::string shell;
    std::string script;

    explicit Installer(const fs::path& sdk) {
#ifdef _WIN32
        wchar_t system[MAX_PATH];
        auto length = GetSystemDirectoryW(system, MAX_PATH);
        if (!length || length >= MAX_PATH) throw Diagnostic{"LYI0001", "无法定位 Windows PowerShell"};
        shell = pathText(fs::path(system) / "WindowsPowerShell/v1.0/powershell.exe");
        script = pathText(sdk / "libexec/lyra/install.ps1");
#else
        shell = "/bin/sh";
        script = pathText(sdk / "libexec/lyra/install.sh");
#endif
        if (!fs::is_regular_file(fromUtf8(script)) || !fs::is_regular_file(sdk / "share/lyra/sdk-sha256.txt"))
            throw Diagnostic{"LYI0001", "自更新需要带文件清单和安装器的 Lyra SDK：" + pathText(sdk)};
    }

    void run(std::initializer_list<llvm::StringRef> arguments, unsigned timeout, std::string_view operation) const {
        std::vector<llvm::StringRef> argv{shell};
        if constexpr (windows) argv.insert(argv.end(), {"-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File"});
        argv.push_back(script);
        argv.insert(argv.end(), arguments);
        std::string reason;
        auto code = llvm::sys::ExecuteAndWait(shell, argv, std::nullopt, {}, timeout, 0, &reason);
        if (code == 0) return;
        if (reason.empty()) reason = "退出状态 " + std::to_string(code);
        throw Diagnostic{"LYI0001", std::string(operation) + "失败：" + reason};
    }
};

bool hasAsset(const json::Array& assets, llvm::StringRef name) {
    return std::ranges::any_of(assets, [&](const json::Value& value) {
        auto asset = value.getAsObject();
        return asset && asset->getString("name") == name;
    });
}

std::optional<SemVer> latestRelease(const Installer& installer, const SemVer& current, bool prerelease) {
    constexpr unsigned pageSize = 100;
    StagingDirectory scratch(fs::temp_directory_path());
    auto response = scratch.path / "releases.json";
    auto output = pathText(response);
    std::optional<SemVer> latest;
    for (unsigned page = 1;; ++page) {
        auto number = std::to_string(page);
        if (page == 1) std::cout << "正在获取 SDK 发布列表…\n" << std::flush;
        else std::cout << "正在获取 SDK 发布列表（第 " << page << " 页）…\n" << std::flush;
        if constexpr (windows) installer.run({"-ReleasePage", number, "-ReleaseOutput", output}, 40, "获取 SDK 发布列表");
        else installer.run({"--release-page", number, "--release-output", output}, 40, "获取 SDK 发布列表");

        if (fs::file_size(response) > 16 * 1024 * 1024) throw Diagnostic{"LYI0001", "SDK 发布列表超出大小限制"};
        auto bytes = llvm::MemoryBuffer::getFile(output);
        if (!bytes) throw Diagnostic{"LYI0001", "无法读取 SDK 发布列表：" + bytes.getError().message()};
        auto parsed = json::parse((*bytes)->getBuffer());
        if (!parsed) throw Diagnostic{"LYI0001", "无效的 SDK 发布列表：" + llvm::toString(parsed.takeError())};
        auto releases = parsed->getAsArray();
        if (!releases) throw Diagnostic{"LYI0001", "无效的 SDK 发布列表：应为 JSON 数组"};

        for (const auto& item : *releases) {
            auto release = item.getAsObject();
            if (!release || release->getBoolean("draft").value_or(true)) continue;
            auto tag = release->getString("tag_name");
            if (!tag || !tag->starts_with("v")) continue;
            auto candidate = parseSemVer(tag->drop_front().str());
            if (!candidate || candidate->compare(current) <= 0 || (latest && candidate->compare(*latest) <= 0)) continue;
            if (!prerelease && (!candidate->pre.empty() || release->getBoolean("prerelease").value_or(false))) continue;
            auto assets = release->getArray("assets");
            if (assets && hasAsset(*assets, "SHA256SUMS") && hasAsset(*assets, "lyra-" + candidate->text + '-' + sdkReleaseSuffix))
                latest = std::move(candidate);
        }
        if (releases->size() < pageSize) return latest;
    }
}
}

export int selfUpdate(std::span<const std::string_view> args, std::string_view version) {
    bool check = false, prerelease = false;
    for (auto argument : args) {
        if (argument == "--check" && !check) check = true;
        else if (argument == "--prerelease" && !prerelease) prerelease = true;
        else throw Diagnostic{"LYC0001", usage};
    }
    auto current = parseSemVer(version);
    if (!current) throw Diagnostic{"LYI0001", "SDK 版本不是有效的 SemVer：" + std::string(version)};
    const auto& sdk = sdkRoot();
    Installer installer(sdk);
    auto latest = latestRelease(installer, *current, prerelease || !current->pre.empty());
    if (!latest) {
        std::cout << "Lyra " << version << " 已是可用的最新版本\n";
        return 0;
    }
    std::cout << "Lyra " << version << " → " << latest->text << '\n' << std::flush;
    if (check) return 0;
    auto directory = pathText(sdk);
    auto tag = "v" + latest->text;
#ifdef _WIN32
    auto pid = std::to_string(GetCurrentProcessId());
    installer.run({"-InstallDir", directory, "-Tag", tag, "-ExpectedVersion", current->text, "-NoPath", "-WaitProcessId", pid}, 1500, "准备 SDK 更新");
#else
    installer.run({"--install-dir", directory, "--tag", tag, "--expected-version", current->text, "--no-path"}, 1500, "安装 SDK 更新");
#endif
    return 0;
}

}
