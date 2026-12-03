module;
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/SHA256.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

export module lyra.generation;
import lyra.generator_process;
import lyra.platform;
import lyra.resources;
import lyra.source;
import lyra.syntax;

export namespace lyra {

inline constexpr auto generationRecordFile = "lyra.generated.json";

struct GenerationPath {
    std::string path;
    bool directory;
    auto operator<=>(const GenerationPath&) const = default;
};

struct GenerationTask {
    std::string tool;
    std::vector<std::string> arguments;
    std::vector<GenerationPath> inputs, outputs;
    std::set<std::string> publishInputs;
    std::map<std::string, std::string> toolDigests;
    std::optional<std::string> sourceMap;
    bool network{};
    std::optional<std::string> condition{};
};

using GenerationTasks = std::map<std::string, GenerationTask, std::less<>>;

struct GenerationRecord {
    std::string declaration, tool, platform, toolDigest;
    std::map<std::string, std::string> inputs, outputs;
};

using GenerationRecords = std::map<std::string, GenerationRecord, std::less<>>;
struct GenerationState {
    GenerationTasks tasks;
    GenerationRecords records;
    std::optional<std::set<std::string, std::less<>>> active{};

    bool enabled(std::string_view name) const { return !active || active->contains(name); }
};
struct GenerationMapping { std::string generated, input; std::int64_t generatedLine, inputLine, lineCount; };

struct GenerationLock;
std::shared_ptr<GenerationLock> lockGeneration(const std::filesystem::path& root, bool exclusive);

bool generationDigest(std::string_view value);
bool generationOutputContains(const GenerationPath& output, std::string_view path);
std::optional<std::string_view> generationOwner(const GenerationTasks& tasks, std::string_view path);
std::optional<std::string> inactiveGeneratedPath(const GenerationState* generation, std::string_view path);
void selectGeneration(GenerationState& generation, const std::filesystem::path& root, const Configuration& context);
void validateGenerationTasks(const GenerationTasks& tasks);
GenerationRecords generationRecords(std::string_view text, std::string_view label, const GenerationState* selection = nullptr);
GenerationRecords loadGenerationRecords(const std::filesystem::path& root, const GenerationState* selection = nullptr);
std::vector<GenerationMapping> generationMappings(const GenerationTask& task, std::string_view text);
ResourceTree verifyGeneration(const GenerationState& generation, const std::filesystem::path& root,
    const ResourceTree* archive = nullptr, bool preparingPublication = false);

struct GenerationOptions { std::string task; bool offline{}, plan{}; std::set<std::string> grants; };
void generate(const std::filesystem::path& root, std::string_view package, std::string_view version,
    std::string_view manifest, GenerationState state, const GenerationOptions& options);

}

namespace lyra {
namespace fs = std::filesystem;
namespace json = llvm::json;
using std::string;
using std::string_view;

namespace {

[[noreturn]] void invalid(string message) { throw Diagnostic{"LYGEN0001", std::move(message)}; }

[[noreturn]] void stale(string_view name, string message) {
    throw Diagnostic{"LYGEN0002", "生成任务 " + string(name) + "：" + std::move(message) + "。运行 lyra generate " + string(name) + " 刷新"};
}

fs::path generationDirectory(const fs::path& root) { return root / ".lyra/generate"; }

bool link(const fs::path& path, fs::file_status status) {
    if (fs::is_symlink(status)) return true;
#ifdef _WIN32
    auto flags = GetFileAttributesW(path.c_str());
    return flags != INVALID_FILE_ATTRIBUTES && (flags & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    (void)path;
    return false;
#endif
}

void checkPath(const fs::path& root, const fs::path& relative) {
    auto current = root;
    for (const auto& part : relative) {
        current /= part;
        if (link(current, fs::symlink_status(current))) invalid("生成路径不能穿过符号链接：" + pathText(current));
    }
}

string read(const fs::path& path) {
    auto size = fs::file_size(path);
    std::ifstream input(path, std::ios::binary);
    string result(size, '\0');
    if (!input || !input.read(result.data(), result.size()) || input.peek() != std::char_traits<char>::eof() || input.bad())
        invalid("无法完整读取生成文件：" + pathText(path));
    return result;
}

void write(const fs::path& path, string_view bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output.write(bytes.data(), bytes.size());
    output.close();
    if (!output) invalid("无法写入生成文件：" + pathText(path));
}

string render(json::Object object) { return llvm::formatv("{0:2}\n", json::Value(std::move(object))).str(); }

struct Hash {
    llvm::SHA256 digest;
    void add(string_view value) { digest.update(std::to_string(value.size()) + ':'); digest.update(value); }
    string finish() { const auto value = digest.final(); return llvm::toHex(value, true); }
};

string declarationDigest(const GenerationTask& task) {
    Hash hash;
    hash.add("lyra-generate-v1");
    hash.add(task.tool);
    hash.add(task.network ? "network" : "offline");
    hash.add(task.sourceMap.value_or(""));
    hash.add(std::to_string(task.arguments.size()));
    for (const auto& value : task.arguments) hash.add(value);
    auto describe = [&](const auto& paths) {
        hash.add(std::to_string(paths.size()));
        for (const auto& entry : paths) { hash.add(entry.path); hash.add(entry.directory ? "d" : "f"); }
    };
    describe(task.inputs);
    describe(task.outputs);
    hash.add(std::to_string(task.publishInputs.size()));
    for (const auto& path : task.publishInputs) hash.add(path);
    for (const auto& [target, digest] : task.toolDigests) { hash.add(target); hash.add(digest); }
    if (task.condition) { hash.add("cfg"); hash.add(*task.condition); }
    return hash.finish();
}

bool intersects(const GenerationPath& first, const GenerationPath& second) {
    return generationOutputContains(first, second.path) || generationOutputContains(second, first.path);
}

using TaskOrder = std::vector<GenerationTasks::const_iterator>;

string disabledTask(string_view name, const GenerationTask& definition) {
    return "生成任务 " + string(name) + " 在当前配置下停用（cfg: " + *definition.condition + "）";
}

TaskOrder order(const GenerationTasks& tasks, std::optional<string_view> task = {}, const GenerationState* selection = nullptr) {
    TaskOrder result;
    std::set<string_view> active, complete;
    auto visit = [&](auto&& self, GenerationTasks::const_iterator current) -> void {
        const auto& [name, details] = *current;
        if (complete.contains(name)) return;
        if (selection && !selection->enabled(name)) invalid(disabledTask(name, details));
        if (!active.insert(name).second) invalid("生成任务的输入输出形成依赖环：" + name);
        for (const auto& input : details.inputs) for (auto producer = tasks.begin(); producer != tasks.end(); ++producer)
            if (std::ranges::any_of(producer->second.outputs, [&](const auto& output) { return intersects(input, output); })) {
                if (selection && !selection->enabled(producer->first))
                    invalid("生成任务 " + name + " 的输入 " + input.path + " 依赖停用的产物。" + disabledTask(producer->first, producer->second));
                self(self, producer);
            }
        active.erase(name);
        complete.insert(name);
        result.push_back(current);
    };
    if (task) {
        auto selected = tasks.find(*task);
        if (selected == tasks.end()) invalid("没有生成任务 " + string(*task));
        visit(visit, selected);
    } else for (auto current = tasks.begin(); current != tasks.end(); ++current)
        if (!selection || selection->enabled(current->first)) visit(visit, current);
    return result;
}

ResourceTree tree(const fs::path& root, const ResourceTree* archive, const GenerationPath& path, string_view name) {
    ResourceTree result;
    try {
        result = selectResources(root, archive, sourceText(root / generationRecordFile, {}, {}), EmbedExpression{{path.path, {}}});
    } catch (const Diagnostic&) {
        stale(name, "缺少或无法读取 " + path.path);
    }
    if (path.directory == bool(result.at(path.path))) stale(name, "文件和目录类型不匹配 " + path.path);
    return result;
}

void mergeTree(ResourceTree& output, const ResourceTree& input) {
    for (const auto& [path, bytes] : input) {
        auto [found, inserted] = output.try_emplace(path, bytes);
        if (!inserted && (bool(found->second) != bool(bytes) || (bytes && *bytes != *found->second)))
            invalid("收集生成产物期间文件发生变化：" + path);
    }
}

void membership(const fs::path& root, const GenerationTasks& tasks, const string& name, const ResourceTree& staged);

void verifyMapping(const GenerationTask& task, const ResourceTree& outputs) {
    if (!task.sourceMap) return;
    auto mapping = outputs.find(*task.sourceMap);
    if (mapping == outputs.end() || !mapping->second) invalid("生成任务缺少源码映射文件：" + *task.sourceMap);
    for (const auto& item : generationMappings(task, *mapping->second)) {
        auto generated = outputs.find(item.generated);
        if (generated == outputs.end() || !generated->second) invalid("源码映射指向不存在的生成文件：" + item.generated);
    }
}

void verifyTask(const GenerationState& generation, const fs::path& root, const ResourceTree* archive,
    const string& name, ResourceTree* published) {
    const auto& task = generation.tasks.at(name);
    auto known = generation.records.find(name);
    if (known == generation.records.end()) stale(name, "缺少生成来源记录");
    const auto& saved = known->second;
    if (saved.declaration != declarationDigest(task) || saved.tool != task.tool) stale(name, "任务声明已变更");
    if (auto expected = task.toolDigests.find(saved.platform); expected != task.toolDigests.end() && expected->second != saved.toolDigest)
        stale(name, "生成工具摘要与声明不一致");
    ResourceTree outputs;
    auto verify = [&](const auto& paths, const auto& hashes, bool output) {
        if (hashes.size() != paths.size()) stale(name, "生成来源记录的路径集合不匹配");
        for (const auto& path : paths) {
            auto digest = hashes.find(path.path);
            if (digest == hashes.end()) stale(name, "记录缺少 " + path.path);
            auto publish = output || task.publishInputs.contains(path.path);
            if (archive && !publish) continue;
            auto content = tree(root, archive, path, name);
            if (resourceDigest(content) != digest->second) stale(name, string(output ? "产物已修改 " : "输入已变更 ") + path.path);
            if (publish && published) mergeTree(*published, content);
            if (output) mergeTree(outputs, content);
        }
    };
    verify(task.inputs, saved.inputs, false);
    verify(task.outputs, saved.outputs, true);
    verifyMapping(task, outputs);
    if (!archive) membership(root, generation.tasks, name, outputs);
}

json::Object recordObject(const GenerationRecords& records) {
    auto hashes = [](const auto& paths) {
        json::Object values;
        for (const auto& [path, digest] : paths) values[path] = digest;
        return values;
    };
    json::Object values;
    for (const auto& [name, record] : records) values[name] = json::Object{
        {"declaration", record.declaration}, {"tool", record.tool}, {"platform", record.platform}, {"sha256", record.toolDigest},
        {"inputs", hashes(record.inputs)}, {"outputs", hashes(record.outputs)}};
    return json::Object{{"format", 1}, {"tasks", std::move(values)}};
}

json::Value parse(string_view text, string_view label) {
    auto value = json::parse(text);
    if (!value) { llvm::consumeError(value.takeError()); invalid("生成记录不是有效的 JSON：" + string(label)); }
    return std::move(*value);
}

struct PublicationPath { string path; bool old; };

std::vector<PublicationPath> pendingPaths(const fs::path& pending) {
    auto data = parse(read(pending / "paths.json"), "paths.json");
    const auto* entries = data.getAsArray();
    if (!entries) invalid("中断生成事务的路径记录无效");
    std::vector<PublicationPath> paths;
    for (const auto& value : *entries) {
        const auto* object = value.getAsObject();
        auto name = object ? object->getString("path") : std::nullopt;
        auto old = object ? object->getBoolean("old") : std::nullopt;
        if (!name || !old || !resourcePath(*name) || name->starts_with(".lyra/") || name->starts_with(".git/"))
            invalid("中断生成事务的路径无效");
        paths.push_back({name->str(), *old});
    }
    return paths;
}

void moveFile(const fs::path& from, const fs::path& to) {
    fs::create_directories(to.parent_path());
    fs::rename(from, to);
}

void retire(const fs::path& pending) {
    StagingDirectory cleanup(pending.parent_path());
    fs::rename(pending, cleanup.path / "completed");
}

void recover(const fs::path& root) {
    auto pending = generationDirectory(root) / "pending";
    if (!fs::exists(pending)) return;
    checkPath(root, pending.lexically_relative(root));
    auto paths = pendingPaths(pending);
    for (const auto& item : paths | std::views::reverse) {
        auto relative = fromUtf8(item.path);
        checkPath(root, relative);
        auto output = root / relative;
        auto backup = pending / "old" / relative;
        const bool hadBackup = fs::exists(backup);
        if (hadBackup || (!item.old && !fs::exists(pending / "next" / relative))) {
            if (fs::exists(output)) moveFile(output, pending / "discard" / relative);
            if (hadBackup) moveFile(backup, output);
        }
    }
    retire(pending);
}

void publish(const fs::path& root, const ResourceTree& outputs, const GenerationTask& task, const GenerationRecords& records) {
    auto directory = generationDirectory(root);
    auto pending = directory / "pending";
    StagingDirectory preparing(directory);
    std::vector<PublicationPath> paths;
    json::Array journal;
    auto add = [&](const string& path) {
        auto relative = fromUtf8(path);
        checkPath(root, relative);
        auto old = fs::exists(root / relative);
        if (old) resourceLocation(root, sourceText(root / generationRecordFile, {}, {}), EmbedExpression{{path, {}}});
        paths.push_back({path, old});
        journal.emplace_back(json::Object{{"path", path}, {"old", old}});
    };
    for (const auto& output : task.outputs) add(output.path);
    for (const auto& [name, bytes] : outputs) {
        auto path = preparing.path / "next" / fromUtf8(name);
        if (bytes) write(path, *bytes);
        else fs::create_directories(path);
    }
    add(generationRecordFile);
    write(preparing.path / "next" / generationRecordFile, render(recordObject(records)));
    write(preparing.path / "paths.json", llvm::formatv("{0}\n", json::Value(std::move(journal))).str());
    fs::rename(preparing.path, pending);
    try {
        for (const auto& item : paths) {
            auto path = fromUtf8(item.path);
            if (item.old) moveFile(root / path, pending / "old" / path);
            moveFile(pending / "next" / path, root / path);
        }
        retire(pending);
    } catch (...) {
        recover(root);
        throw;
    }
}

struct Tool { fs::path file; string bytes, digest, grant; bool network; };

Tool prepareTool(const fs::path& root, string_view package, string_view version, const string& name, const GenerationTask& task, bool offline) {
    fs::path executable;
    if (task.tool.find('/') != task.tool.npos) {
        auto relative = fromUtf8(task.tool);
        checkPath(root, relative);
        executable = fs::canonical(root / relative);
    } else {
        auto program = llvm::sys::findProgramByName(task.tool);
        if (!program) invalid("找不到生成工具 " + task.tool + "（" + name + "）");
        executable = fs::canonical(fromUtf8(*program));
    }
    auto bytes = read(executable);
    auto digest = llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(bytes)), true);
    if (auto expected = task.toolDigests.find(nativePackageTarget); expected != task.toolDigests.end() && expected->second != digest)
        invalid("工具 SHA-256 与清单不符：" + task.tool);
    auto network = task.network && !offline;
    Hash approval;
    approval.add("lyra-generation-approval-v1");
    approval.add(pathText(root)); approval.add(package); approval.add(version); approval.add(name);
    approval.add(declarationDigest(task)); approval.add(nativePackageTarget); approval.add(digest);
    approval.add(network ? "network" : "offline");
    return {std::move(executable), std::move(bytes), std::move(digest), approval.finish(), network};
}

void membership(const fs::path& root, const GenerationTasks& tasks, const string& name, const ResourceTree& staged) {
    std::set<fs::path> modules;
    for (const auto& [path, content] : staged)
        if (content && path.starts_with("src/") && path.ends_with(".ly")) modules.insert(fromUtf8(path).parent_path());
    for (const auto& module : modules) if (fs::is_directory(root / module))
        for (const auto& item : fs::directory_iterator(root / module)) {
            auto path = pathText(item.path().lexically_relative(root));
            if (item.path().extension() != ".ly" || item.is_directory()) continue;
            if (generationOwner(tasks, path) != name) invalid("生成模块目录同时包含其他来源的 Lyra 文件：" + path);
        }
}

}

struct GenerationLock {
#ifdef _WIN32
    HANDLE file;
    ~GenerationLock() { CloseHandle(file); }
#else
    int file;
    ~GenerationLock() { close(file); }
#endif
};

std::shared_ptr<GenerationLock> lockGeneration(const fs::path& root, bool exclusive) {
    auto directory = generationDirectory(root);
    checkPath(root, directory.lexically_relative(root));
    fs::create_directories(directory);
    auto path = directory / "outputs.lock";
#ifdef _WIN32
    auto file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) invalid("无法打开生成任务锁：" + pathText(path));
    auto lock = std::shared_ptr<GenerationLock>(new GenerationLock{file});
    OVERLAPPED position{};
    if (!LockFileEx(file, exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0, 0, 1, 0, &position)) invalid("无法锁定生成任务：" + pathText(path));
#else
    auto file = open(path.c_str(), O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_RDWR, 0600);
    if (file < 0) invalid("无法打开生成任务锁：" + pathText(path));
    auto lock = std::shared_ptr<GenerationLock>(new GenerationLock{file});
    int status;
    do { status = flock(file, exclusive ? LOCK_EX : LOCK_SH); } while (status && errno == EINTR);
    if (status) invalid("无法锁定生成任务：" + pathText(path));
#endif
    return lock;
}

bool generationDigest(string_view text) {
    return text.size() == 64 && std::ranges::all_of(text, [](char byte) { return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f'); });
}

bool generationOutputContains(const GenerationPath& output, string_view path) {
    return path == output.path || (output.directory && path.size() > output.path.size() && path.starts_with(output.path) && path[output.path.size()] == '/');
}

std::optional<string_view> generationOwner(const GenerationTasks& tasks, string_view path) {
    for (const auto& [name, task] : tasks) if (std::ranges::any_of(task.outputs, [&](const auto& output) { return generationOutputContains(output, path); })) return name;
    return {};
}

std::optional<std::string> inactiveGeneratedPath(const GenerationState* generation, std::string_view path) {
    if (!generation || !generation->active) return {};
    auto owner = generationOwner(generation->tasks, path);
    if (owner && !generation->enabled(*owner)) return std::string(path) + " 属于停用的产物。" + disabledTask(*owner, generation->tasks.find(*owner)->second);
    return {};
}

void selectGeneration(GenerationState& generation, const fs::path& root, const Configuration& context) {
    generation.active.emplace();
    for (const auto& [name, task] : generation.tasks) {
        if (task.condition) {
            auto source = sourceText(root / "lyra.json", *task.condition, {});
            if (!evaluateConfiguration(parseConfigurationPredicate(source), source, context)) continue;
        }
        generation.active->insert(name);
    }
    order(generation.tasks, {}, &generation);
}

void validateGenerationTasks(const GenerationTasks& tasks) {
    std::vector<std::pair<string_view, const GenerationPath*>> owned;
    for (const auto& [name, task] : tasks) {
        auto tool = string_view(task.tool);
        if (tool.starts_with("./")) tool.remove_prefix(2);
        for (const auto& output : task.outputs) {
            if (task.tool.find('/') != task.tool.npos && generationOutputContains(output, tool))
                invalid("生成任务不能覆盖自己的工具：" + task.tool);
            for (const auto& [other, path] : owned) {
                auto nested = [](string_view parent, string_view child) {
                    return child.starts_with(parent) && child.size() > parent.size() && child[parent.size()] == '/';
                };
                if (output.path == path->path || nested(output.path, path->path) || nested(path->path, output.path))
                    invalid("生成任务 " + name + " 与 " + string(other) + " 的产物路径重叠：" + output.path + "、" + path->path);
            }
            owned.emplace_back(name, &output);
        }
        if (task.sourceMap && generationOwner(tasks, *task.sourceMap) != name) invalid("源码映射必须是该任务的产物：" + *task.sourceMap);
    }
    order(tasks);
}

GenerationRecords generationRecords(string_view text, string_view label, const GenerationState* selection) {
    if (text.empty()) return {};
    auto value = parse(text, label);
    auto* root = value.getAsObject();
    auto* tasks = root && root->getInteger("format") == 1 ? root->getObject("tasks") : nullptr;
    if (!tasks) invalid("无效的生成来源记录：" + string(label));
    GenerationRecords result;
    for (const auto& [key, item] : *tasks) {
        if (selection && !selection->enabled(key.str())) continue;
        auto* task = item.getAsObject();
        auto field = [&](const char* name) -> string {
            auto value = task ? task->getString(name) : std::nullopt;
            if (!value || value->empty()) invalid("生成来源记录缺少 " + key.str() + '.' + name);
            return value->str();
        };
        GenerationRecord record{field("declaration"), field("tool"), field("platform"), field("sha256"), {}, {}};
        if (!generationDigest(record.declaration) || !generationDigest(record.toolDigest)) invalid("生成来源记录包含无效摘要：" + key.str());
        auto hashes = [&](const char* name, auto& target) {
            auto* entries = task->getObject(name);
            if (!entries) invalid("生成来源记录缺少 " + key.str() + '.' + name);
            for (const auto& [path, item] : *entries) {
                auto digest = item.getAsString();
                if (!digest || !generationDigest(*digest) || !resourcePath(path.str())) invalid("生成来源记录包含无效路径或摘要：" + path.str());
                target.emplace(path.str(), digest->str());
            }
        };
        hashes("inputs", record.inputs);
        hashes("outputs", record.outputs);
        result.emplace(key.str(), std::move(record));
    }
    return result;
}

GenerationRecords loadGenerationRecords(const fs::path& root, const GenerationState* selection) {
    auto path = root / generationRecordFile;
    checkPath(root, generationRecordFile);
    return fs::is_regular_file(path) ? generationRecords(read(path), pathText(path), selection) : GenerationRecords{};
}

std::vector<GenerationMapping> generationMappings(const GenerationTask& task, string_view text) {
    auto value = parse(text, task.sourceMap.value_or("sourceMap"));
    auto* root = value.getAsObject();
    auto* mappings = root && root->getInteger("version") == 1 ? root->getArray("mappings") : nullptr;
    if (!mappings) invalid("源码映射需要 version: 1 和 mappings");
    std::vector<GenerationMapping> result;
    auto contained = [](const auto& paths, string_view path) {
        return resourcePath(path) && std::ranges::any_of(paths, [&](const auto& entry) { return generationOutputContains(entry, path); });
    };
    for (const auto& entry : *mappings) {
        const auto* item = entry.getAsObject();
        if (!item) invalid("源码映射条目必须是 JSON 对象");
        auto generated = item->getString("generated"), input = item->getString("input");
        auto generatedLine = item->getInteger("generatedLine"), inputLine = item->getInteger("inputLine");
        auto count = item->getInteger("lineCount").value_or(1);
        if (!generated || !input || !generated->ends_with(".ly") || !contained(task.outputs, *generated) || !contained(task.inputs, *input) ||
            !generatedLine || *generatedLine < 1 || !inputLine || *inputLine < 1 || count < 1 ||
            count > std::numeric_limits<std::int64_t>::max() - std::max(*generatedLine, *inputLine)) invalid("源码映射的路径或行号无效");
        result.push_back({generated->str(), input->str(), *generatedLine, *inputLine, count});
    }
    std::ranges::sort(result, [](const auto& first, const auto& second) {
        return std::tie(first.generated, first.generatedLine) < std::tie(second.generated, second.generatedLine);
    });
    for (std::size_t i = 1; i < result.size(); ++i) {
        const auto& prior = result[i - 1];
        if (prior.generated == result[i].generated && prior.generatedLine + prior.lineCount > result[i].generatedLine)
            invalid("源码映射的生成行区间重叠：" + prior.generated);
    }
    return result;
}

ResourceTree verifyGeneration(const GenerationState& generation, const fs::path& root, const ResourceTree* archive, bool preparingPublication) {
    if (generation.active && generation.active->empty()) return {};
    if (!archive && fs::exists(generationDirectory(root) / "pending"))
        invalid("上一次生成任务尚未完成发布，请运行 lyra generate 恢复");
    ResourceTree result;
    for (const auto& [name, task] : generation.tasks) if (generation.enabled(name))
        verifyTask(generation, root, archive, name, preparingPublication ? &result : nullptr);
    return result;
}

void generate(const fs::path& root, string_view package, string_view version, string_view manifest,
    GenerationState state, const GenerationOptions& options) {
    const auto& tasks = state.tasks;
    if (tasks.empty()) invalid("包清单没有生成任务：" + pathText(root / "lyra.json"));
    auto selected = order(tasks, options.task.empty() ? std::nullopt : std::optional<string_view>(options.task), &state);
    auto first = options.task.empty() ? selected.begin() : selected.end() - 1;
    auto checkManifest = [&] {
        if (read(root / "lyra.json") != manifest) invalid("生成期间包清单发生变化");
    };
    std::shared_ptr<GenerationLock> lock;
    if (!options.plan) {
        lock = lockGeneration(root, true);
        recover(root);
        checkManifest();
    }
    std::vector<Tool> tools;
    for (auto it = first; it != selected.end(); ++it) {
        const auto& [name, task] = **it;
        auto tool = prepareTool(root, package, version, name, task, options.offline);
        if (options.plan || !options.grants.contains(tool.grant)) {
            std::cout << package << '@' << version << ' ' << name << "\n  " << pathText(tool.file) << " sha256=" << tool.digest << '\n';
            for (const auto& argument : task.arguments) std::cout << "  arg " << llvm::formatv("{0}", json::Value(argument)).str() << '\n';
            for (const auto& input : task.inputs) std::cout << "  input " << input.path << (input.directory ? "/" : "") << '\n';
            for (const auto& output : task.outputs) std::cout << "  output " << output.path << (output.directory ? "/" : "") << '\n';
            std::cout << "  " << (tool.network ? "network" : "offline") << " --allow " << tool.grant << '\n';
        }
        tools.push_back(std::move(tool));
    }
    if (options.plan) return;
    if (std::ranges::any_of(tools, [&](const auto& tool) { return !options.grants.contains(tool.grant); }))
        throw Diagnostic{"LYGEN0003", "生成任务需要以上内容摘要的授权，请使用 --allow"};
    try { state.records = loadGenerationRecords(root); }
    catch (const Diagnostic& error) { std::cerr << "warning: " << error.message << '\n'; }
    std::erase_if(state.records, [&](const auto& entry) { return !tasks.contains(entry.first); });
    for (auto it = selected.begin(); it != first; ++it) verifyTask(state, root, nullptr, (*it)->first, nullptr);
    for (auto it = first; it != selected.end(); ++it) {
        const auto& [name, task] = **it;
        const auto& tool = tools[static_cast<std::size_t>(it - first)];
        StagingDirectory stage(generationDirectory(root));
        auto work = stage.path / "work";
        fs::create_directories(work);
        fs::create_directories(stage.path / "tmp");
        GenerationRecord record{declarationDigest(task), task.tool, nativePackageTarget, tool.digest, {}, {}};
        for (const auto& input : task.inputs) {
            auto content = tree(root, nullptr, input, name);
            record.inputs[input.path] = resourceDigest(content);
            for (const auto& [path, bytes] : content) {
                auto destination = work / fromUtf8(path);
                if (bytes) write(destination, *bytes); else fs::create_directories(destination);
            }
        }
        for (const auto& output : task.outputs) fs::create_directories((work / fromUtf8(output.path)).parent_path());
        auto executable = task.tool.find('/') == task.tool.npos ? stage.path / "tool" / tool.file.filename()
            : (work / fromUtf8(task.tool)).lexically_normal();
        write(executable, tool.bytes);
        if constexpr (!windows) fs::permissions(executable, fs::perms::owner_exec, fs::perm_options::add);
        runGenerator(executable, work, task.arguments, tool.network);
        checkPath(stage.path, "work");
        for (const auto& input : task.inputs) if (resourceDigest(tree(root, nullptr, input, name)) != record.inputs.at(input.path))
            stale(name, "执行期间输入发生变化 " + input.path);
        ResourceTree outputs;
        for (const auto& output : task.outputs) {
            auto content = tree(work, nullptr, output, name);
            record.outputs[output.path] = resourceDigest(content);
            mergeTree(outputs, content);
        }
        membership(root, tasks, name, outputs);
        verifyMapping(task, outputs);
        state.records.insert_or_assign(name, std::move(record));
        checkManifest();
        publish(root, outputs, task, state.records);
    }
}

}
