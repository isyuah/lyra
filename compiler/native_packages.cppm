module;
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/BLAKE3.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Process.h>
#include <llvm/Support/Program.h>

export module lyra.native_packages;
import lyra.build;
import lyra.packages;
import lyra.platform;
import lyra.source;

namespace lyra {
namespace fs = std::filesystem;
namespace json = llvm::json;

export using NativeToolFingerprint = std::function<std::optional<std::string>(NativePackageTool)>;

export struct NativeLibraries {
    std::unique_ptr<StagingDirectory> staging;
    std::vector<fs::path> libraries;
    std::optional<std::string> fingerprint() const;
};

namespace {

void hashText(llvm::BLAKE3& digest, llvm::StringRef text) {
    digest.update(std::to_string(text.size()));
    digest.update(":");
    digest.update(text);
}

void runTool(NativePackageTool tool, const std::vector<std::string>& command, const fs::path& stderrFile, const std::string& label) {
    auto binary = executablePath(sdkRoot() / "libexec/lyra" / fromUtf8(nativePackageToolName(tool)));
    if (!fs::is_regular_file(binary)) throw Diagnostic{"LYB0004", "SDK 缺少 C 工具：" + pathText(binary)};
    auto binaryText = pathText(binary);
    auto hostLibraries = pathText(sdkRoot() / "lib/lyra/host");
    std::string_view program = windows ? std::string_view(binaryText) : linuxLoader;
    std::vector<llvm::StringRef> arguments{program};
    if constexpr (!windows) arguments.insert(arguments.end(), {"--library-path", hostLibraries, binaryText});
    for (const auto& argument : command) arguments.emplace_back(argument);
    auto log = pathText(stderrFile);
    std::optional<llvm::StringRef> redirects[] = {llvm::StringRef{}, std::nullopt, llvm::StringRef(log)};
    std::string reason;
    auto status = llvm::sys::ExecuteAndWait(program, arguments, std::nullopt, redirects, 120, 0, &reason);
    if (status == 0) return;
    if (auto captured = llvm::MemoryBuffer::getFile(log)) reason += (*captured)->getBuffer().str();
    throw Diagnostic{"LYB0004", label + "（退出码 " + std::to_string(status) + "）：\n" + reason};
}

std::optional<std::vector<fs::path>> readDependencies(const fs::path& file) {
    auto input = llvm::MemoryBuffer::getFile(pathText(file));
    if (!input) return {};
    auto text = (*input)->getBuffer();
    if (!text.consume_front("lyra:")) return {};
    std::vector<fs::path> paths;
    std::string name;
    while (!text.empty()) {
        const char ch = text.front();
        text = text.drop_front();
        if (ch == '\\' && (text.consume_front("\r\n") || text.consume_front("\n"))) continue;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (!name.empty()) paths.push_back(fs::absolute(fromUtf8(name)));
            name.clear();
        } else if (ch == '\\' && !text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '#' || text.front() == ':')) {
            name.push_back(text.front());
            text = text.drop_front();
        } else {
            if (ch == '$') text.consume_front("$");
            name.push_back(ch);
        }
    }
    if (!name.empty()) paths.push_back(fs::absolute(fromUtf8(name)));
    if (paths.empty()) return {};
    return paths;
}

std::string stagedPathKey(const fs::path& path, const fs::path& root) {
    auto relative = path.lexically_relative(root);
    if (!relative.empty() && *relative.begin() != "..") return "staged/" + pathText(relative);
    return "external/" + pathText(path);
}

void hashPreprocessor(llvm::BLAKE3& digest, llvm::StringRef text, llvm::StringRef root) {
    while (!text.empty()) {
        auto [line, rest] = text.split('\n');
        text = rest;
        auto [marker, name] = line.split('"');
        // Clang's line markers contain the physical staging directory even with -ffile-prefix-map.
        if (marker.starts_with("# ") && marker.size() > 2 && llvm::isDigit(marker[2]) && name.starts_with(root) &&
            name.size() > root.size() && (name[root.size()] == '/' || name[root.size()] == '\\')) {
            hashText(digest, "staged line marker");
            hashText(digest, marker);
            hashText(digest, name.drop_front(root.size()));
        } else {
            hashText(digest, "line");
            hashText(digest, line);
        }
    }
    hashText(digest, "end of preprocessing");
}

struct NativeInputs {
    std::string key, preprocessed;
    std::map<fs::path, std::string> files;
};

void preprocess(const std::vector<std::string>& flags, const fs::path& source, const fs::path& output, const fs::path& deps,
    const fs::path& log, const std::string& failure) {
    auto command = flags;
    if (!deps.empty()) command.insert(command.end(), {"-MD", "-MF", pathText(deps), "-MT", "lyra"});
    command.insert(command.end(), {"-E", pathText(source), "-o", pathText(output)});
    runTool(NativePackageTool::Compiler, command, log, failure);
}

std::optional<NativeInputs> probeInputs(const std::vector<std::string>& flags, const fs::path& source, const fs::path& root,
    const fs::path& scratch, const fs::path& log, const std::string& failure, std::string_view tools) {
    preprocess(flags, source, scratch / "source.i", scratch / "source.d", log, failure);
    auto text = llvm::MemoryBuffer::getFile(pathText(scratch / "source.i"));
    auto dependencies = readDependencies(scratch / "source.d");
    if (!text || !dependencies) return {};

    NativeInputs inputs;
    llvm::BLAKE3 digest;
    hashText(digest, "lyra-c-object-v2");
    hashText(digest, tools);
    hashText(digest, pathText(fs::current_path()));
    hashText(digest, stagedPathKey(source, root));
    auto prefix = pathText(root);
    hashText(digest, std::to_string(flags.size()));
    for (const auto& flag : flags) {
        auto [before, after] = llvm::StringRef(flag).split(prefix);
        hashText(digest, before);
        hashText(digest, after);
    }
    hashPreprocessor(digest, (*text)->getBuffer(), prefix);
    for (const auto& file : *dependencies) {
        auto [entry, inserted] = inputs.files.try_emplace(file);
        if (!inserted) continue;
        auto hash = fileContentKey(file);
        if (!hash) return {};
        entry->second = *hash;
        hashText(digest, stagedPathKey(file, root));
        hashText(digest, *hash);
    }
    if (!inputs.files.contains(source)) return {};
    inputs.preprocessed = (*text)->getBuffer().str();
    inputs.key = llvm::toHex(digest.final(), true);
    return inputs;
}

bool compileSnapshot(const NativeInputs& inputs, std::vector<std::string> command, const fs::path& source,
    const fs::path& object, const fs::path& scratch, const fs::path& log, const std::string& failure) {
    json::Array files;
    for (const auto& [file, hash] : inputs.files) {
        auto snapshot = scratch / ("input" + std::to_string(files.size()));
        fs::copy_file(file, snapshot);
        if (fileContentKey(snapshot) != hash) return false;
        files.push_back(json::Object{{"type", "file"}, {"name", pathText(file)}, {"external-contents", pathText(snapshot)}});
    }
    auto overlay = scratch / "inputs.json";
    std::ofstream spec(overlay, std::ios::binary);
    spec << llvm::formatv("{0}", json::Value(json::Object{{"version", 0}, {"redirecting-with", "redirect-only"},
        {"case-sensitive", !windows}, {"use-external-names", false}, {"roots", std::move(files)}})).str();
    spec.close();
    if (!spec) return false;
    command.insert(command.end(), {"-ivfsoverlay", pathText(overlay)});
    preprocess(command, source, scratch / "frozen.i", {}, log, failure);
    auto frozen = llvm::MemoryBuffer::getFile(pathText(scratch / "frozen.i"));
    if (!frozen || (*frozen)->getBuffer() != inputs.preprocessed) return false;

    // LLVM's inline assembler has file reads outside Clang's virtual filesystem.
    if (inputs.preprocessed.find("asm") != std::string::npos || inputs.preprocessed.find("##") != std::string::npos ||
        inputs.preprocessed.find("?" "?=") != std::string::npos) {
        auto inspect = command;
        auto ir = scratch / "source.ll";
        inspect.insert(inspect.end(), {"-S", "-emit-llvm", "-Xclang", "-disable-llvm-passes", pathText(source), "-o", pathText(ir)});
        runTool(NativePackageTool::Compiler, inspect, log, failure);
        auto module = llvm::MemoryBuffer::getFile(pathText(ir));
        if (!module) return false;
        auto irText = (*module)->getBuffer();
        if (irText.contains(" asm ") || irText.contains(" asm(")) return false;
    }
    command.insert(command.end(), {"-c", pathText(source), "-o", pathText(object)});
    runTool(NativePackageTool::Compiler, command, log, failure);
    return true;
}

bool cacheableToolEnvironment() {
    if (llvm::sys::Process::GetEnv("CCC_OVERRIDE_OPTIONS")) return false;
    if constexpr (!windows) {
        for (auto name : {"LD_PRELOAD", "LD_AUDIT"}) {
            if (auto value = llvm::sys::Process::GetEnv(name); value && !value->empty()) return false;
        }
        if (auto value = llvm::sys::Process::GetEnv("LD_LIBRARY_PATH"); value && !value->empty()) {
            auto directory = fromUtf8(*value);
            std::error_code error;
            if (!directory.is_absolute() || !fs::equivalent(directory, sdkRoot() / "lib/lyra/host", error)) return false;
        }
    }
    return true;
}

void compileObject(std::vector<std::string> command, const fs::path& source, const fs::path& root, const fs::path& object,
    const fs::path& scratch, const fs::path& log, const fs::path& cache, const std::string& failure, const std::optional<std::string>& tools,
    const NativeToolFingerprint& toolFingerprint) {
    if (tools) {
        try {
            fs::create_directory(scratch);
            if (auto inputs = probeInputs(command, source, root, scratch, log, failure, *tools)) {
                auto entry = cache / "objects" / (inputs->key + ".object");
                if (restoreCachedNative(entry, inputs->key, object) && toolFingerprint(NativePackageTool::Compiler) == tools) return;
                if (compileSnapshot(*inputs, command, source, object, scratch, log, failure) && toolFingerprint(NativePackageTool::Compiler) == tools) {
                    storeCachedNative(entry, inputs->key, object);
                    return;
                }
            }
        } catch (const Diagnostic&) {
            // Run the original command below for native features outside the cache's input snapshot.
        } catch (const fs::filesystem_error&) {
            // Cache files are optional. The original command still diagnoses input or output failures.
        }
    }
    command.insert(command.end(), {"-c", pathText(source), "-o", pathText(object)});
    runTool(NativePackageTool::Compiler, command, log, failure);
}

void verifyArchive(std::string_view bytes, const std::string& where) {
    auto fail = [&](const std::string& detail) { throw Diagnostic{"LYB0004", "原生归档 " + where + "：" + detail}; };
    auto archive = llvm::object::Archive::create(llvm::MemoryBufferRef(bytes, where));
    if (!archive) fail(llvm::toString(archive.takeError()));
    if ((*archive)->isThin()) fail("不接受依赖外部目标文件的 thin archive");
    std::string invalid;
    llvm::Error error = llvm::Error::success();
    for (const auto& member : (*archive)->children(error)) {
        auto binary = member.getAsBinary();
        if (!binary) { invalid = llvm::toString(binary.takeError()); break; }
        const auto* object = llvm::dyn_cast<llvm::object::ObjectFile>(binary->get());
        const auto architecture = arm64 ? llvm::Triple::aarch64 : llvm::Triple::x86_64;
        if (!object || !(windows ? object->isCOFF() : object->isELF()) || !object->isRelocatableObject() || object->getArch() != architecture) {
            invalid = "只接受 " + std::string(nativePackageTarget) + " 的可重定位目标文件，不接受导入库和 LLVM bitcode";
            break;
        }
    }
    if (error) fail(llvm::toString(std::move(error)));
    if (!invalid.empty()) fail(invalid);
}

std::vector<const ResolvedPackage*> nativeOrder(const PackageGraph& graph, std::string_view entry) {
    std::map<std::string_view, const ResolvedPackage*> packages;
    for (const auto& package : graph.packages) packages.emplace(package.id, &package);
    std::set<std::string_view> visited;
    std::vector<const ResolvedPackage*> order;
    auto visit = [&](auto&& self, std::string_view id) -> void {
        if (!visited.insert(id).second) return;
        auto* package = packages.at(id);
        for (const auto& [alias, dependency] : package->dependencies) self(self, dependency);
        if (!package->native.sources.empty() || !package->native.archives.empty()) order.push_back(package);
    };
    visit(visit, entry);
    std::ranges::reverse(order);
    return order;
}

}

std::optional<std::string> NativeLibraries::fingerprint() const {
    if (libraries.empty()) return std::string{};
    llvm::BLAKE3 digest;
    for (const auto& file : libraries) {
        auto hash = fileContentKey(file);
        if (!hash) return {};
        hashText(digest, *hash);
    }
    return llvm::toHex(digest.final(), true);
}

export NativeLibraries buildNativePackages(const PackageGraph& graph, std::string_view entry, const fs::path& output, NativeBuildOptions options,
    bool rebuild, const NativeToolFingerprint& toolFingerprint) {
    NativeLibraries result;
    auto order = nativeOrder(graph, entry);
    if (order.empty()) return result;
    result.staging = std::make_unique<StagingDirectory>(fs::absolute(output).parent_path());
    const auto& stage = result.staging->path;
    auto log = stage / "tools.log";
    auto cache = cacheOverride();
    cache = cache.empty() ? graph.workspace / "build/.lyra-cache/native" : cache / "compiler/native";
    const bool cacheSources = !rebuild && cacheableToolEnvironment() && std::ranges::any_of(order, [](auto* package) {
        return !package->native.sources.empty();
    });
    const auto clang = cacheSources ? toolFingerprint(NativePackageTool::Compiler) : std::optional<std::string>{};
    const auto archiver = cacheSources ? toolFingerprint(NativePackageTool::Archiver) : std::optional<std::string>{};
    for (std::size_t index = 0; index < order.size(); ++index) {
        const auto& package = *order[index];
        const auto& native = package.native;
        auto root = stage / ("pkg" + std::to_string(index));
        auto archive = native.archives.find(nativePackageTarget);
        if (!native.archives.empty() && archive == native.archives.end())
            throw Diagnostic{"LYB0004", package.name + " 未声明目标 " + nativePackageTarget + " 的静态库"};
        std::size_t total = 0;
        std::set<fs::path> staged;
        auto copy = [&](const fs::path& file, bool binary) {
            if (fs::exists(output) && fs::equivalent(output, package.root / file))
                throw Diagnostic{"LYI0001", "输出不能覆盖原生输入：" + pathText(package.root / file)};
            if (!staged.insert(file).second) {
                if (binary) throw Diagnostic{"LYB0004", "同一个原生文件不能同时用作头文件和静态库：" + pathText(package.root / file)};
                return;
            }
            auto data = readNativePackageFile(package.root, file);
            total += data.size();
            if (total > 64 * 1024 * 1024) throw Diagnostic{"LYB0004", package.name + " 的原生输入超过 64 MiB"};
            if (binary) verifyArchive(data, pathText(package.root / file));
            auto target = root / file;
            fs::create_directories(target.parent_path());
            std::ofstream stream(target, std::ios::binary);
            stream.write(data.data(), data.size());
            stream.close();
            if (!stream) throw Diagnostic{"LYB0004", "无法写入原生构建暂存文件：" + pathText(target)};
        };
        if (!native.sources.empty()) {
            for (const auto& file : native.sources) copy(file, false);
            for (const auto& file : native.headers) copy(file, false);
            auto clangHeaders = sdkRoot() / "libexec/lyra" / (windows ? "native-clang/include" : "clang/include");
            std::vector<std::string> flags{"--no-default-config", "-fno-autolink", "-fintegrated-as", "-fno-crash-diagnostics", "-fPIC", "-Werror=date-time", options.release ? "-O2" : "-O0",
                "-fdebug-compilation-dir=.",
                "-ffile-prefix-map=" + pathText(root) + '=' + pathText(package.root), "-I", pathText(root / "native")};
            if (options.release) flags.insert(flags.end(), {"-ffunction-sections", "-fdata-sections"});
            if (!options.release || options.debugInfo) {
                flags.emplace_back("-g");
                if constexpr (windows) flags.emplace_back("-gcodeview");
            }
            for (const auto& directory : native.includeDirs) {
                if (!fs::is_directory(root / directory)) throw Diagnostic{"LYB0004", "没有已声明头文件的包含目录：" + pathText(package.root / directory)};
                flags.insert(flags.end(), {"-I", pathText(root / directory)});
            }
            auto work = stage / ("build" + std::to_string(index));
            fs::create_directory(work);
            auto generated = work / "libnative.a";
            std::vector<std::string> archived{"rcsD", pathText(generated)};
            llvm::BLAKE3 archiveDigest;
            hashText(archiveDigest, "lyra-c-archive-v1");
            hashText(archiveDigest, archived[0]);
            if (archiver) hashText(archiveDigest, *archiver);
            bool cacheArchive = archiver.has_value();
            for (std::size_t source = 0; source < native.sources.size(); ++source) {
                auto name = "source" + std::to_string(source);
                auto object = work / (name + (windows ? ".obj" : ".o"));
                const auto& file = native.sources[source];
                auto language = nativeSourceLanguage(file).value();
                auto command = nativeCompilerFlags(language, clangHeaders);
                command.insert(command.end(), flags.begin(), flags.end());
                auto failure = language == NativeSourceLanguage::C ? "C 编译失败：" : "C++ 编译失败：";
                compileObject(std::move(command), root / file, root, object, work / name, log, cache,
                    failure + pathText(package.root / file), clang, toolFingerprint);
                archived.push_back(pathText(object));
                if (cacheArchive) {
                    auto hash = fileContentKey(object);
                    cacheArchive = hash.has_value();
                    if (hash) {
                        hashText(archiveDigest, pathText(object.filename()));
                        hashText(archiveDigest, *hash);
                    }
                }
            }
            auto archiveKey = llvm::toHex(archiveDigest.final(), true);
            auto record = cache / "archives" / (archiveKey + ".archive");
            cacheArchive = cacheArchive && toolFingerprint(NativePackageTool::Archiver) == archiver;
            if (!cacheArchive || !restoreCachedNative(record, archiveKey, generated)) {
                runTool(NativePackageTool::Archiver, archived, log, "归档原生目标文件失败：" + package.name);
                if (cacheArchive && toolFingerprint(NativePackageTool::Archiver) == archiver) storeCachedNative(record, archiveKey, generated);
            }
            result.libraries.push_back(std::move(generated));
        }
        if (archive != native.archives.end()) {
            for (const auto& file : archive->second) {
                copy(file, true);
                result.libraries.push_back(root / file);
            }
        }
    }
    return result;
}

}
