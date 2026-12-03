#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/raw_ostream.h>
#include "timing.hpp"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <llvm/Support/ConvertUTF.h>
#endif

import lyra.build;
import lyra.build_cache;
import lyra.c_import;
import lyra.check;
import lyra.check_cache;
import lyra.configuration;
import lyra.doc;
import lyra.generation;
import lyra.format;
import lyra.lsp;
import lyra.modules;
import lyra.native_packages;
import lyra.packages;
import lyra.platform;
import lyra.resources;
import lyra.self_update;

namespace fs = std::filesystem;
namespace json = llvm::json;
using namespace lyra;

namespace {
constexpr auto usage = "lyra --help | --version\n"
                       "lyra self-update [--check] [--prerelease]\n"
                       "lyra lsp --stdio\n"
                       "lyra fmt [--check] <文件.ly>...\n"
                       "lyra doc (<包目录> [--locked] [--offline] [--cfg <键=值或包名:键=值>]... | --stdlib) [--target <目标>]... [--release] [-o <文件>] [--diagnostics=json]\n"
                       "lyra doc --compare <旧参考数据.json> <新参考数据.json> [--fail-on-breaking]\n"
                       "lyra import-c <头文件> [-I <包含目录>] [-D <宏[=值]>] [-o <新文件.ly> [--adapter <新文件.c> [--varargs <调用形状>]...]]\n"
                       "lyra new <目录> [--name <包名>] [--lib]\n"
                       "lyra check|build|run|test <包目录> [--locked] [--offline] [--diagnostics=json]\n"
                       "lyra check <包目录> [--target <目标>] [--release] [--test <ID>] [--no-incremental] [--timings]\n"
                       "lyra check|build|run|test <包目录> [--cfg <键=值或包名:键=值>]...\n"
                       "lyra test <包目录> [--list [--target <目标>]] [--filter <片段>] [--case <ID>]... [--format=json] [--timings] [--timeout-seconds <秒>]\n"
                       "lyra test <包目录> [--bench | --fuzz [--seed <UInt64>] [--iterations <轮数> | --iteration <从零开始的轮次>]]\n"
                       "lyra test <包目录> [--coverage <LCOV 报告路径>]\n"
                       "lyra build <包目录> [-o <产物>] [--release] [--debug-info] [--link <C库>] | run <包目录> [--release] [--debug-info] [--link <C库>] [-- <程序实参>...]\n"
                       "lyra build|run|test <包目录> [--rebuild]\n"
                       "lyra lock|fetch [目录] [--locked] [--offline] | lock [目录] --update\n"
                       "lyra add <包名>|--path <目录> [--version <范围>|--exact] [--registry <URL>] [--as <简称>] [--no-fetch]\n"
                       "lyra remove <简称或包名> [--offline] | update [简称或包名] [--no-fetch]\n"
                       "lyra tree | why <简称或包名> | outdated [--all] [--exit-code] [--offline]\n"
                       "lyra cache path|verify|prune [--older-than <时长>] [--max-size <大小>]\n"
                       "lyra generate [任务] [--package <目录>] [--target <目标>] [--release] [--test] [--cfg <键=值>]... [--offline] [--plan | --allow <摘要>...]\n"
                       "lyra pack <目录> [-o <源码包>|--registry <本地目录>]\n"
                       "lyra config set registry <URL> | config get|unset registry\n"
                       "lyra login|logout [<注册中心 URL>]\n"
                       "lyra publish <目录> [--registry <URL>] [--metadata <JSON>] [--readme <Markdown>]\n"
                       "lyra search [查询] [--registry <URL>] [--limit <条数>] [--cursor <游标>] [--sort <relevance|recent|name>]\n"
                       "    [--keyword <关键词>]... [--license <SPDX>]... [--publisher <handle>]...\n"
                       "lyra registry yank|unyank|ban|unban ...（详见 lyra registry --help）";

struct Options {
    std::string_view command;
    fs::path directory;
    std::optional<fs::path> output;
    PackageOptions packages{};
    NativeBuildOptions native{};
    std::vector<std::string_view> arguments{};
    std::vector<fs::path> libraries{};
    bool listTests{}, testJson{}, rebuild{}, buildProgress{};
    bool noIncremental{}, timings{};
    std::optional<std::string_view> testFilter{};
    std::vector<std::string_view> testCases{};
    unsigned testTimeout{};
    TestSuite testSuite{TestSuite::Tests};
    std::optional<std::uint64_t> fuzzSeed{};
    std::optional<std::int64_t> fuzzIterations{}, fuzzIteration{};
    std::optional<fs::path> coverageOutput{};
    ConfigurationOptions configuration{};
    std::optional<std::string_view> checkTest{};
};

std::uint64_t decimalArgument(std::string_view value, std::string_view option) {
    std::uint64_t number{};
    auto last = value.data() + value.size();
    auto [end, error] = std::from_chars(value.data(), last, number);
    if (error != std::errc{} || end != last) throw Diagnostic{"LYC0001", std::string(option) + " 需要非负的十进制整数"};
    return number;
}

Options options(const std::vector<std::string_view>& args, const std::vector<std::string_view>& arguments, bool separator, bool json) {
    auto command = args.front();
    if (command != "check" && command != "build" && command != "run" && command != "test") throw Diagnostic{"LYC0001", usage};
    if (separator && command != "run") throw Diagnostic{"LYC0001", usage};
    Options result{command, {}, {}, {}, {}, arguments};
    bool explicitTarget = false;
    result.buildProgress = command == "build" && !json;
    for (std::size_t index = 1; index < args.size(); ++index) {
        auto arg = args[index];
        if (arg == "--locked" && !result.packages.locked) result.packages.locked = true;
        else if (arg == "--offline" && !result.packages.offline) result.packages.offline = true;
        else if (arg == "--no-incremental" && command == "check" && !result.noIncremental) result.noIncremental = true;
        else if (arg == "--target" && !explicitTarget && index + 1 < args.size()) {
            result.configuration.target = &configurationTarget(args[++index]);
            explicitTarget = true;
        }
        else if (arg == "--cfg" && index + 1 < args.size()) result.configuration.overrides.push_back(parseConfigurationOverride(args[++index]));
        else if (arg == "--test" && command == "check" && !result.checkTest && index + 1 < args.size()) result.checkTest = args[++index];
        else if (arg == "--timings" && (command == "check" || command == "test") && !result.timings) result.timings = true;
        else if (arg == "--list" && command == "test" && !result.listTests) result.listTests = true;
        else if (arg == "--format=json" && command == "test" && !result.testJson) result.testJson = true;
        else if (arg == "--filter" && command == "test" && !result.testFilter && index + 1 < args.size()) result.testFilter = args[++index];
        else if (arg == "--case" && command == "test" && index + 1 < args.size()) result.testCases.push_back(args[++index]);
        else if (arg == "--bench" && command == "test" && result.testSuite == TestSuite::Tests) result.testSuite = TestSuite::Benchmarks;
        else if (arg == "--fuzz" && command == "test" && result.testSuite == TestSuite::Tests) result.testSuite = TestSuite::Fuzz;
        else if (arg == "--coverage" && command == "test" && !result.coverageOutput && index + 1 < args.size() && !args[index + 1].starts_with('-'))
            result.coverageOutput = fromUtf8(args[++index]);
        else if (arg == "--seed" && command == "test" && !result.fuzzSeed && index + 1 < args.size())
            result.fuzzSeed = decimalArgument(args[++index], arg);
        else if ((arg == "--iterations" || arg == "--iteration") && command == "test" &&
                 !result.fuzzIterations && !result.fuzzIteration && index + 1 < args.size()) {
            auto number = decimalArgument(args[++index], arg);
            if (number > std::numeric_limits<std::int64_t>::max() || (number == 0 && arg == "--iterations"))
                throw Diagnostic{"LYC0001", std::string(arg) + " 超出允许范围"};
            (arg == "--iterations" ? result.fuzzIterations : result.fuzzIteration) = static_cast<std::int64_t>(number);
        }
        else if (arg == "--timeout-seconds" && command == "test" && !result.testTimeout && index + 1 < args.size()) {
            auto value = args[++index];
            auto last = value.data() + value.size();
            auto [end, error] = std::from_chars(value.data(), last, result.testTimeout);
            if (error != std::errc{} || end != last || !result.testTimeout) throw Diagnostic{"LYC0001", "测试超时必须为正整数秒"};
        }
        else if (arg == "--release" && !result.native.release) result.native.release = true;
        else if (arg == "--debug-info" && command != "check" && !result.native.debugInfo) result.native.debugInfo = true;
        else if (arg == "--rebuild" && command != "check" && !result.rebuild) result.rebuild = true;
        else if (arg == "-o" && command == "build" && !result.output && index + 1 < args.size() && !args[index + 1].starts_with('-')) result.output = fromUtf8(args[++index]);
        else if (arg == "--link" && command != "check" && index + 1 < args.size() && !args[index + 1].starts_with('-')) {
            auto path = fs::absolute(fromUtf8(args[++index]));
            if (!fs::is_regular_file(path)) throw Diagnostic{"LYI0001", "找不到原生链接输入：" + pathText(path)};
            auto name = pathText(path.filename());
            auto extension = pathText(path.extension());
            if constexpr (windows) {
                if (extension != ".obj" && extension != ".lib" && extension != ".a")
                    throw Diagnostic{"LYC0001", "--link 只接受 x64 COFF 目标文件 .obj、静态库或导入库 .lib/.a：" + name};
            } else {
                auto version = name.rfind(".so.");
                bool soname = version != name.npos && version + 4 < name.size() && name.find_first_not_of("0123456789.", version + 4) == name.npos;
                if (!soname && extension != ".a" && extension != ".o" && extension != ".so") throw Diagnostic{"LYC0001", "--link 只接受目标文件、静态库或共享库：" + name};
            }
            result.libraries.push_back(std::move(path));
        }
        else if (!arg.empty() && !arg.starts_with('-') && result.directory.empty()) result.directory = fromUtf8(arg);
        else throw Diagnostic{"LYC0001", usage};
    }
    if (result.directory.empty()) throw Diagnostic{"LYC0001", usage};
    if (result.testSuite != TestSuite::Fuzz && (result.fuzzSeed || result.fuzzIterations || result.fuzzIteration))
        throw Diagnostic{"LYC0001", "--seed、--iterations 和 --iteration 用于 --fuzz"};
    if (result.coverageOutput && result.listTests) throw Diagnostic{"LYC0001", "--coverage 需要执行测试"};
    result.native.coverage = result.coverageOutput.has_value();
    result.native.taskSnapshot = result.testTimeout != 0;
    if (result.testSuite == TestSuite::Benchmarks) result.native.release = true;
    result.configuration.release = result.native.release;
    if (result.configuration.target != &nativeTarget && command != "check" && !result.listTests)
        throw Diagnostic{"LYC0001", "原生编译和执行需要目标 SDK：" + std::string(result.configuration.target->name) + "，当前 SDK 为 " + nativePackageTarget};
    return result;
}

struct TestTimings {
    double buildMs{}, loadMs{}, checkMs{}, nativeMs{}, runMs{};
    NativeBuildTimings native;
    bool reusedBuild{};
};

std::vector<NativeArtifact> compile(const Options& opts, Compilation program, bool library, const fs::path& output, std::vector<Diagnostic>& warnings,
    auto&& nativeLibraries, TestTimings* timings) {
    if (opts.buildProgress) llvm::errs() << "==> 正在进行类型检查…\n";
    PhaseTimer checking(timings ? &timings->checkMs : nullptr);
    auto module = check(std::move(program.syntax), program.sources, !library);
    checking.stop();
    warnings.insert(warnings.end(), module.warnings.begin(), module.warnings.end());
    if (library) throw Diagnostic{"LYC0002", "库没有可执行入口；使用 lyra check 或 lyra test 检查库"};
    if (fs::exists(output)) for (const auto& input : program.readOnlyInputs) {
        if (fs::equivalent(input, output)) throw Diagnostic{"LYI0001", "输出路径不能覆盖编译期只读输入：" + pathText(output)};
    }
    if (opts.buildProgress) llvm::errs() << "==> 正在生成并链接原生产物…\n";
    const auto& native = nativeLibraries();
    auto libraries = opts.libraries;
    libraries.insert(libraries.end(), native.libraries.begin(), native.libraries.end());
    return build(module, program.sources, output, opts.native, libraries, timings ? &timings->native : nullptr);
}

void compileCached(const Options& opts, const fs::path& directory, const PackageGraph* graph, std::string_view entry,
    const fs::path& output, bool library, std::vector<Diagnostic>& warnings, auto&& load, const fs::path& test = {}, TestTimings* timings = nullptr) {
    PhaseTimer building(timings ? &timings->buildMs : nullptr);
    if (opts.buildProgress && !opts.rebuild) llvm::errs() << "==> 正在检查构建缓存…\n";
    BuildCache cache(directory, graph, entry, output, opts.native, opts.libraries, test, opts.rebuild);
    std::optional<NativeLibraries> native;
    auto nativeLibraries = [&]() -> const NativeLibraries& {
        if (!native) {
            PhaseTimer preparing(timings ? &timings->nativeMs : nullptr);
            native.emplace(graph ? buildNativePackages(*graph, entry, output, opts.native, opts.rebuild,
                [&](NativePackageTool tool) { return cache.nativeToolFingerprint(tool); }) : NativeLibraries{});
        }
        return *native;
    };
    if (!opts.rebuild && cache.reuse(warnings, [&] { return nativeLibraries().fingerprint(); })) {
        if (timings) timings->reusedBuild = true;
        if (opts.buildProgress) llvm::errs() << "==> 已复用构建产物 " << pathText(output) << '\n';
        return;
    }
    auto firstWarning = warnings.size();
    if (opts.buildProgress) llvm::errs() << "==> 正在加载源码…\n";
    PhaseTimer loading(timings ? &timings->loadMs : nullptr);
    auto program = load();
    loading.stop();
    auto inputs = std::move(program.embeddedInputs);
    auto macroReads = std::move(program.macroReads);
    auto artifacts = compile(opts, std::move(program), library, output, warnings, nativeLibraries, timings);
    cache.store(artifacts, std::span(warnings).subspan(firstWarning), inputs, macroReads, nativeLibraries().fingerprint());
    if (opts.buildProgress) llvm::errs() << "==> 构建完成 " << pathText(output) << '\n';
}

struct TestEntry { std::string id, name, packageId; fs::path root, path; };

std::vector<TestEntry> discoverTests(const PackageGraph& graph, TestSuite suite, const Options& options) {
    std::vector<TestEntry> entries;
    auto ids = graph.entry.empty() ? graph.members : std::vector<std::string>{graph.entry};
    for (const auto& id : ids) {
        auto selected = graph;
        selected.testPackage = id;
        selectPackageInputs(selected, id, false);
        const auto& package = *std::ranges::find(selected.packages, id, &ResolvedPackage::id);
        auto configuration = selected.configurationFor(package);
        for (const auto& path : testEntries(package.root, suite)) {
            auto id = pathText(path.lexically_relative(graph.workspace));
            auto label = package.name + '/' + pathText(path.filename());
            if (options.checkTest && *options.checkTest != id) continue;
            if (!options.testCases.empty() && std::ranges::find(options.testCases, id) == options.testCases.end()) continue;
            if (options.testFilter && options.testCases.empty() && !id.contains(*options.testFilter) && !label.contains(*options.testFilter)) continue;
            if (package.generation && inactiveGeneratedPath(package.generation.get(), pathText(path.lexically_relative(package.root)))) continue;
            if (!activeTestEntry(path, configuration)) continue;
            entries.push_back({std::move(id), std::move(label), package.id, package.root, path});
        }
    }
    std::ranges::sort(entries, {}, &TestEntry::id);
    return entries;
}

std::optional<json::Object> readTaskSnapshot(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    constexpr std::size_t limit = 1024 * 1024;
    std::string bytes(limit + 1, '\0');
    stream.read(bytes.data(), bytes.size());
    auto count = static_cast<std::size_t>(stream.gcount());
    if (!count || count > limit || stream.bad()) return {};
    auto decoded = json::parse(std::string_view(bytes).substr(0, count));
    if (!decoded) { llvm::consumeError(decoded.takeError()); return {}; }
    if (auto* snapshot = decoded->getAsObject()) return std::move(*snapshot);
    return {};
}

void explainSnapshot(Diagnostic& diagnostic, const json::Object& snapshot) {
    if (snapshot.getString("status") == "scheduler-busy") {
        diagnostic.message += "\n任务调度器正忙，未取得等待快照";
        return;
    }
    auto* tasks = snapshot.getArray("tasks");
    if (!tasks || tasks->empty()) return;
    diagnostic.message += "\n异步任务等待快照";
    auto limit = std::min<std::size_t>(tasks->size(), 16);
    for (std::size_t index = 0; index < limit; ++index) {
        auto* task = (*tasks)[index].getAsObject();
        if (!task) continue;
        auto id = task->getInteger("id");
        if (!id) continue;
        auto state = task->getString("state").value_or("unknown");
        auto reason = task->getString("wait").value_or(state);
        diagnostic.message += "\n  #" + std::to_string(*id) + ' ' + reason.str();
        if (auto target = task->getInteger("target")) diagnostic.message += " → #" + std::to_string(*target);
        auto* site = task->getObject("suspended");
        if (!site) site = task->getObject("created");
        if (site) if (auto file = site->getString("file"))
            diagnostic.message += llvm::formatv("  {0}:{1}:{2}", *file, site->getInteger("line").value_or(0), site->getInteger("column").value_or(0)).str();
    }
    if (limit < tasks->size() || snapshot.getBoolean("truncated").value_or(false)) diagnostic.message += "\n  …";
}

using CoverageFiles = std::map<std::string, std::map<std::uint64_t, std::uint64_t>>;

void mergeCoverage(const fs::path& report, const fs::path& workspace, CoverageFiles& files) {
    std::ifstream input(report, std::ios::binary);
    const auto error = [&] { return Diagnostic{"LYC0003", "覆盖率数据无效：" + pathText(report)}; };
    auto read = [&](auto& value) {
        if (!input.read(reinterpret_cast<char*>(&value), sizeof(value))) throw error();
    };
    CoverageFiles current;
    std::uint64_t count{};
    read(count);
    for (std::uint64_t row = 0; row < count; ++row) {
        std::uint64_t size{}, line{};
        std::uint8_t hit{};
        read(size);
        if (!size || size > 1024 * 1024) throw error();
        std::string file(static_cast<std::size_t>(size), '\0');
        if (!input.read(file.data(), file.size())) throw error();
        read(line);
        read(hit);
        if (!line || hit > 1 || file.find_first_of("\r\n\0", 0, 3) != file.npos) throw error();
        auto relative = fromUtf8(file).lexically_relative(workspace);
        if (!relative.empty() && *relative.begin() != "..") current[std::move(file)][line] = hit;
    }
    if (input.peek() != std::char_traits<char>::eof() || input.bad()) throw error();
    for (const auto& [file, lines] : current) for (const auto& [line, hit] : lines) files[file][line] += hit;
}

void publishCoverage(const CoverageFiles& files, const fs::path& destination) {
    auto output = fs::absolute(destination).lexically_normal();
    StagingDirectory staging(output.parent_path());
    auto staged = staging.path / "coverage.info";
    std::ofstream stream(staged, std::ios::binary);
    for (const auto& [file, lines] : files) {
        stream << "TN:\nSF:" << file << '\n';
        std::size_t hitCount{};
        for (const auto& [line, hits] : lines) {
            hitCount += hits != 0;
            stream << "DA:" << line << ',' << hits << '\n';
        }
        stream << "LF:" << lines.size() << "\nLH:" << hitCount << "\nend_of_record\n";
    }
    stream.close();
    if (!stream) throw Diagnostic{"LYI0001", "无法写入覆盖率报告：" + pathText(output)};
    publishExecutable(staged, output);
}

int runTests(const Options& opts, AnalysisDiagnostics& diagnostics) {
    if (!fs::is_regular_file(opts.directory / manifestFile)) throw Diagnostic{"LYK0001", "测试需要包清单 lyra.json"};
    auto packageOptions = opts.packages;
    packageOptions.readOnly = opts.listTests;
    auto graph = resolvePackages(opts.directory, packageOptions);
    configurePackages(graph, opts.configuration);
    if (!opts.listTests) {
        diagnostics.warnings.insert(diagnostics.warnings.end(), graph.warnings.begin(), graph.warnings.end());
        if (!graph.missingOutputs.empty()) throw Diagnostic{"LYK0007", "未执行构建脚本，" + graph.missingOutputs.front()};
    }
    auto entries = discoverTests(graph, opts.testSuite, opts);
    for (auto id : opts.testCases) if (std::ranges::find(entries, id, &TestEntry::id) == entries.end())
        throw Diagnostic{"LYC0003", "找不到测试入口：" + std::string(id)};
    std::erase_if(entries, [&](const TestEntry& entry) {
        return (!opts.testCases.empty() && std::ranges::find(opts.testCases, entry.id) == opts.testCases.end()) ||
            (opts.testFilter && !entry.name.contains(*opts.testFilter) && !entry.id.contains(*opts.testFilter));
    });
    auto readOutput = [](const fs::path& path, bool& truncated) {
        constexpr std::size_t limit = 1024 * 1024;
        std::ifstream input(path, std::ios::binary);
        if (!input) return std::string{};
        std::string text(limit + 1, '\0');
        input.read(text.data(), text.size());
        auto count = static_cast<std::size_t>(input.gcount());
        truncated |= count > limit;
        text.resize(std::min(count, limit));
        return llvm::json::fixUTF8(text);
    };
    auto fuzzSeed = std::to_string(opts.fuzzSeed.value_or(0));
    auto fuzzCount = opts.fuzzIterations.value_or(opts.fuzzIteration ? 1 : 1000);
    auto fuzzFirst = opts.fuzzIteration.value_or(0);
    auto fuzzCountText = std::to_string(fuzzCount);
    auto fuzzFirstText = std::to_string(fuzzFirst);
    std::vector<std::string_view> testArguments;
    if (opts.testSuite == TestSuite::Fuzz) testArguments = {fuzzSeed, fuzzCountText, fuzzFirstText};
    CoverageFiles coverage;
    ParseCache parseCache;
    if (!opts.listTests && entries.size() > 1) parseCache.authored.emplace();
    json::Array results;
    for (const auto& entry : entries) {
        json::Object item{{"id", entry.id}, {"name", entry.name}, {"file", pathText(entry.path)}, {"status", "listed"}};
        if (opts.testSuite != TestSuite::Tests) item["suite"] = opts.testSuite == TestSuite::Benchmarks ? "benchmark" : "fuzz";
        if (opts.listTests) {
            if (!opts.testJson) std::cout << entry.id << '\n';
        } else {
            auto start = std::chrono::steady_clock::now();
            TestTimings timings;
            if (opts.timings) parseCache.stats.emplace();
            auto name = entry.path.stem();
            if constexpr (windows) name += ".exe";
            const char* directory = opts.testSuite == TestSuite::Tests ? "test" : testDirectory(opts.testSuite);
            auto target = entry.root / "build" / directory;
            if (opts.native.coverage) target /= "coverage";
            if (opts.native.taskSnapshot) target /= "timed";
            auto binary = target / (opts.native.release ? "release" : "debug") / name;
            if (opts.testSuite == TestSuite::Fuzz) {
                item["seed"] = fuzzSeed;
                item["iterations"] = fuzzCount;
                item["firstIteration"] = fuzzFirst;
            }
            const char* phase = "build";
            auto failure = [&](Diagnostic error) {
                json::Object detail{{"code", error.code}, {"message", error.message}, {"phase", phase}};
                if (error.site) {
                    detail["file"] = error.site->file;
                    detail["line"] = error.site->start.line;
                    detail["column"] = error.site->start.column;
                }
                item["status"] = "failed";
                item["error"] = std::move(detail);
                diagnostics.add(std::move(error));
            };
            try {
                graph.testPackage = entry.packageId;
                selectPackageInputs(graph, entry.packageId);
                if (!graph.generationErrors.empty()) throw graph.generationErrors.front();
                compileCached(opts, entry.root, &graph, entry.packageId, binary, false, diagnostics.warnings,
                    [&] { return loadProgram(graph, entry.packageId, entry.path, nullptr, &parseCache); },
                    entry.path, opts.timings ? &timings : nullptr);
                phase = "run";
                auto run = [&](const NativeOutput* streams, const fs::path& report = {}, const TestDeadline* deadline = nullptr) {
                    auto arguments = testArguments;
                    auto snapshotPath = deadline ? pathText(deadline->directory) : std::string{};
                    if (deadline) arguments.insert(arguments.end(), {"--lyra-test-task-snapshot", snapshotPath});
                    auto reportPath = pathText(report);
                    if (!report.empty()) arguments.insert(arguments.end(), {"--lyra-test-coverage-output", reportPath});
                    PhaseTimer running(opts.timings ? &timings.runMs : nullptr);
                    auto runStart = std::chrono::steady_clock::now();
                    int status = execute(binary, arguments, streams, deadline);
                    if (opts.testSuite == TestSuite::Benchmarks)
                        item["runDurationNs"] = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - runStart).count();
                    running.stop();
                    if (!report.empty() && (!status || fs::exists(report))) mergeCoverage(report, graph.workspace, coverage);
                    return status;
                };
                int status{};
                if (opts.testJson || opts.native.coverage || opts.testTimeout) {
                    StagingDirectory staging(binary.parent_path());
                    NativeOutput streams{staging.path / "stdout", staging.path / "stderr"};
                    const TestDeadline deadline{opts.testTimeout, staging.path};
                    std::optional<Diagnostic> problem;
                    try { status = run(opts.testJson ? &streams : nullptr, opts.native.coverage ? staging.path / "coverage" : fs::path{},
                        opts.testTimeout ? &deadline : nullptr); }
                    catch (const Diagnostic& error) { problem = error; }
                    if (opts.testJson) {
                        bool truncated = false;
                        item["stdout"] = readOutput(streams.standard, truncated);
                        item["stderr"] = readOutput(streams.error, truncated);
                        if (truncated) item["outputTruncated"] = true;
                    }
                    if (problem) {
                        if (opts.testTimeout) if (auto snapshot = readTaskSnapshot(staging.path / "task-snapshot.json")) {
                            if (opts.testJson) item["taskSnapshot"] = std::move(*snapshot);
                            else explainSnapshot(*problem, *snapshot);
                        }
                        throw *problem;
                    }
                } else status = run(nullptr);
                item["exitCode"] = status;
                if (status) {
                    auto message = pathText(entry.path) + " 测试退出码：" + std::to_string(status);
                    if (opts.testSuite == TestSuite::Fuzz) message += "（seed " + fuzzSeed + ", first iteration " + fuzzFirstText + "）";
                    throw Diagnostic{"LYC0003", std::move(message)};
                }
                item["status"] = "passed";
                if (!opts.testJson) std::cout << "ok " << entry.name << '\n';
            } catch (const Diagnostic& error) { failure(error); }
            catch (const fs::filesystem_error& error) { failure({"LYI0001", error.what()}); }
            item["durationMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            if (opts.timings) {
                const auto& parse = *parseCache.stats;
                if (opts.testJson) item["timings"] = json::Object{{"reusedBuild", timings.reusedBuild}, {"buildMs", timings.buildMs},
                    {"loadMs", timings.loadMs}, {"parseMs", parse.parseMs}, {"parsedFiles", parse.parsedFiles}, {"reusedFiles", parse.reusedFiles},
                    {"checkMs", timings.checkMs}, {"nativeMs", timings.nativeMs}, {"codegenMs", timings.native.codegenMs},
                    {"linkMs", timings.native.linkMs}, {"runMs", timings.runMs}};
                else std::cout << llvm::formatv("{0}  构建 {1:F2} ms{2}  加载 {3:F2} ms（解析 {4:F2} ms，解析 {5} 文件，复用 {6} 文件）"
                    "  检查 {7:F2} ms  原生依赖 {8:F2} ms  代码生成 {9:F2} ms  链接 {10:F2} ms  执行 {11:F2} ms\n",
                    entry.id, timings.buildMs, timings.reusedBuild ? "（复用产物）" : "", timings.loadMs, parse.parseMs, parse.parsedFiles,
                    parse.reusedFiles, timings.checkMs, timings.nativeMs, timings.native.codegenMs, timings.native.linkMs, timings.runMs).str();
            }
        }
        if (opts.testJson) results.emplace_back(std::move(item));
    }
    if (opts.testJson) std::cout << llvm::formatv("{0}\n", json::Value(json::Object{{"tests", std::move(results)}})).str();
    if (!opts.listTests && entries.empty()) throw Diagnostic{"LYC0003", "没有匹配的 " + std::string(testDirectory(opts.testSuite)) + "/*.ly 测试入口"};
    if (opts.coverageOutput) publishCoverage(coverage, *opts.coverageOutput);
    return !diagnostics.errors.empty();
}

int project(const Options& opts, AnalysisDiagnostics& diagnostics) {
    if (opts.command == "test") return runTests(opts, diagnostics);
    auto analyze = [&](const fs::path& root, bool library, const PackageGraph* graph, std::string_view entry, auto&& load) {
        AnalysisDiagnostics current;
        using Clock = std::chrono::steady_clock;
        std::chrono::duration<double, std::milli> loadTime{}, checkTime{};
        BodyCheckStats stats;
        auto run = [&](CheckCacheMode mode) {
            const auto start = Clock::now();
            auto program = load(current);
            const auto loaded = Clock::now();
            loadTime += loaded - start;
            try { stats = checkCompilation(std::move(program), !library, current, root, graph, entry, mode); }
            catch (const FunctionBodyRequired&) {
                checkTime += Clock::now() - loaded;
                throw;
            }
            checkTime += Clock::now() - loaded;
        };
        try {
            try { run(opts.noIncremental ? CheckCacheMode::Full : CheckCacheMode::Incremental); }
            catch (const FunctionBodyRequired&) {
                current = {};
                run(CheckCacheMode::Refresh);
            }
        } catch (const Diagnostic& error) { current.add(error); }
        if (opts.timings) {
            auto result = json::Object{{"package", pathText(root)}, {"loadMs", loadTime.count()}, {"checkMs", checkTime.count()},
                {"checkedBodies", stats.checked}, {"reusedBodies", stats.reused}};
            std::cout << llvm::formatv("{0}\n", json::Value(std::move(result))).str();
        }
        for (auto& error : current.errors) diagnostics.errors.push_back(std::move(error));
        for (auto& warning : current.warnings) diagnostics.warnings.push_back(std::move(warning));
    };
    auto binary = [&](const fs::path& root) { return opts.output.value_or(executablePath(root / "build" / (opts.native.release ? "release" : "debug") / "app")); };
    if (!fs::exists(opts.directory / manifestFile)) {
        if (opts.packages.locked || opts.packages.offline) throw Diagnostic{"LYK0001", "此操作需要包清单 lyra.json"};
        if (opts.checkTest || !opts.configuration.overrides.empty()) throw Diagnostic{"LYK0001", "自定义 cfg 和测试需要包清单 lyra.json"};
        Configuration configuration{opts.configuration.target, opts.configuration.release};
        if (opts.command == "check") {
            analyze(opts.directory, false, nullptr, {}, [&](auto& current) { return loadLooseProgram(loadSources(opts.directory), &current, nullptr, configuration); });
            return !diagnostics.errors.empty();
        }
        auto output = binary(opts.directory);
        compileCached(opts, opts.directory, nullptr, {}, output, false, diagnostics.warnings, [&]() -> Compilation {
            return loadLooseProgram(loadSources(opts.directory), nullptr, nullptr, configuration);
        });
        return opts.command == "build" ? 0 : execute(output, opts.arguments);
    }
    if (opts.buildProgress) llvm::errs() << "==> 正在解析包依赖…\n";
    auto graph = resolvePackages(opts.directory, opts.packages);
    configurePackages(graph, opts.configuration);
    diagnostics.warnings.insert(diagnostics.warnings.end(), graph.warnings.begin(), graph.warnings.end());
    if (!graph.missingOutputs.empty()) throw Diagnostic{"LYK0007", "未执行构建脚本，" + graph.missingOutputs.front()};
    if (graph.entry.empty() && opts.command != "check") throw Diagnostic{"LYC0002", "请指定要运行的 workspace 成员目录"};
    if (opts.output && fs::exists(*opts.output)) {
        for (const auto& package : graph.packages) if (fs::equivalent(*opts.output, package.root / manifestFile)) throw Diagnostic{"LYI0001", "输出不能覆盖包清单"};
        if (fs::equivalent(*opts.output, graph.workspace / "lyra.lock")) throw Diagnostic{"LYI0001", "输出不能覆盖包锁"};
    }
    if (opts.checkTest) {
        for (auto suite : {TestSuite::Tests, TestSuite::Benchmarks, TestSuite::Fuzz}) {
            graph.configuration.release = opts.configuration.release || suite == TestSuite::Benchmarks;
            auto tests = discoverTests(graph, suite, opts);
            auto test = std::ranges::find(tests, *opts.checkTest, &TestEntry::id);
            if (test == tests.end()) continue;
            graph.testPackage = test->packageId;
            selectPackageInputs(graph, test->packageId);
            if (!graph.generationErrors.empty()) throw graph.generationErrors.front();
            analyze(test->root, false, &graph, test->packageId, [&](auto& current) {
                return loadProgram(graph, test->packageId, test->path, nullptr, nullptr, false, &current);
            });
            return !diagnostics.errors.empty();
        }
        throw Diagnostic{"LYC0003", "当前配置下找不到测试入口：" + std::string(*opts.checkTest)};
    }
    auto entries = graph.entry.empty() ? graph.members : std::vector<std::string>{graph.entry};
    for (const auto& id : entries) {
        selectPackageInputs(graph, id);
        if (!graph.generationErrors.empty()) throw graph.generationErrors.front();
        const auto& package = *std::ranges::find(graph.packages, id, &ResolvedPackage::id);
        if (opts.command == "check") {
            analyze(package.root, package.library, &graph, id, [&](auto& current) { return loadProgram(graph, id, {}, nullptr, nullptr, false, &current); });
            continue;
        }
        auto output = binary(package.root);
        compileCached(opts, package.root, &graph, id, output, package.library, diagnostics.warnings,
            [&] { return loadProgram(graph, id); });
        graph.generationLocks.clear();
        return opts.command == "build" ? 0 : execute(output, opts.arguments);
    }
    return !diagnostics.errors.empty();
}

int format(const std::vector<std::string_view>& args) {
    std::vector<fs::path> files;
    bool checkOnly = false;
    for (auto arg : std::views::drop(args, 1)) {
        if (arg == "--check" && !checkOnly) checkOnly = true;
        else if (!arg.empty() && !arg.starts_with('-')) files.push_back(fs::absolute(fromUtf8(arg)));
        else throw Diagnostic{"LYC0001", usage};
    }
    if (files.empty()) throw Diagnostic{"LYC0001", usage};
    for (const auto& file : files) formatFile(file, checkOnly);
    return 0;
}

int run(std::vector<std::string_view> args) {
    auto separator = std::ranges::find(args, "--");
    bool forwards = separator != args.end();
    std::vector<std::string_view> arguments;
    if (forwards) { arguments.assign(separator + 1, args.end()); args.erase(separator, args.end()); }
    bool json = std::erase(args, "--diagnostics=json") > 0;
    AnalysisDiagnostics diagnostics;
    auto failure = [&](Diagnostic error) {
        diagnostics.errors.push_back(std::move(error));
        reportDiagnostics(diagnostics.warnings, diagnostics.errors, json);
    };
    try {
        if (args.size() == 1 && args[0] == "--version" && !forwards) { std::cout << "lyra " LYRA_TOOLCHAIN_VERSION "\n"; return 0; }
        if (args.size() == 1 && args[0] == "--help") { std::cout << usage << '\n'; return 0; }
        if (args.empty()) throw Diagnostic{"LYC0001", usage};
        if (args.size() == 2 && args[0] == "lsp" && args[1] == "--stdio" && !forwards && !json) return languageServer();
        if (args[0] == "import-c") {
            if (forwards) throw Diagnostic{"LYC0001", usage};
            return importC(args, json);
        }
        int code;
        if (args[0] == "self-update") {
            if (forwards) throw Diagnostic{"LYC0001", usage};
            code = selfUpdate(std::span(args).subspan(1), LYRA_TOOLCHAIN_VERSION);
        } else if (args[0] == "fmt") {
            if (forwards) throw Diagnostic{"LYC0001", usage};
            code = format(args);
        } else if (args[0] == "doc") {
            if (forwards) throw Diagnostic{"LYC0001", usage};
            code = documentReference(std::span(args).subspan(1), LYRA_TOOLCHAIN_VERSION, diagnostics);
        } else if (isPackageCommand(args[0])) {
            if (forwards) throw Diagnostic{"LYC0001", usage};
            code = packageCommand(args, diagnostics);
        } else code = project(options(args, arguments, forwards, json), diagnostics);
        diagnostics.sort();
        reportDiagnostics(diagnostics.warnings, diagnostics.errors, json);
        return code;
    } catch (const Diagnostic& error) {
        failure(error);
        return error.code == "LYC0001" ? 2 : 1;
    } catch (const PackageError& error) { failure(error.diagnostic()); }
    catch (const fs::filesystem_error& error) { failure({"LYI0001", error.what()}); }
    return 1;
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    std::vector<std::string> words(argc - 1);
    for (int index = 1; index < argc; ++index) {
        if (!llvm::convertWideToUTF8(argv[index], words[index - 1])) {
            report({"LYC0001", "命令行包含无效的 UTF-16"}, false);
            return 1;
        }
    }
    return run({words.begin(), words.end()});
}
#else
int main(int argc, char** argv) { return run({argv + 1, argv + argc}); }
#endif
