module;
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <compare>
#include <cstdint>
#include <ctime>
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
#include <variant>
#include <vector>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/Base64.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>
#include "json_metadata.hpp"
#include "semver.hpp"

export module lyra.packages;
import lyra.configured_syntax;
import lyra.configuration;
import lyra.generation;
import lyra.platform;
import lyra.registry;
import lyra.resources;
import lyra.source;
import lyra.syntax;

export namespace lyra {

inline constexpr char manifestFile[] = "lyra.json";

struct PackageOptions { bool locked = false, offline = false, update = false, readOnly = false; };
struct PackageError {
    std::string code, message;
    std::optional<Span> span{};
    std::vector<std::filesystem::path> registryInputs{};
    std::vector<DependencyStep> chain{};
    std::string suggestion{};
    std::optional<ProtocolDetail> protocolDetail{};

    Diagnostic diagnostic() const {
        Diagnostic result{code, message};
        result.hint = suggestion;
        result.chain = chain;
        result.protocolDetail = protocolDetail;
        return result;
    }
};
struct NativePackage {
    std::vector<std::filesystem::path> sources, headers, includeDirs;
    std::map<std::string, std::vector<std::filesystem::path>> archives;
};
struct ConditionalNative { std::string condition; NativePackage inputs; };
struct NativeDeclaration { NativePackage common; std::vector<ConditionalNative> when; };
struct ResolvedPackage {
    std::string id, name, version;
    std::filesystem::path root;
    std::map<std::string, std::string> dependencies;
    bool library{};
    std::map<std::string, std::map<std::string, std::filesystem::path>> macroInputs{};
    NativePackage native{};
    std::shared_ptr<const ResourceTree> resources{};
    std::shared_ptr<const GenerationState> generation{};
    ConfiguredPackage configuration{};
    std::shared_ptr<const NativeDeclaration> nativeDeclaration{};
    std::shared_ptr<const std::string> packedGenerationRecord{};
};
struct PackageGraph {
    std::filesystem::path workspace;
    std::string entry;
    std::vector<ResolvedPackage> packages;
    std::vector<Diagnostic> warnings;
    std::vector<std::string> missingOutputs, members;
    std::vector<std::filesystem::path> registryInputs{};
    std::vector<std::shared_ptr<GenerationLock>> generationLocks{};
    std::vector<Diagnostic> generationErrors{};
    std::vector<std::shared_ptr<FileLock>> cacheLeases{};
    Configuration configuration{};
    std::string testPackage{};

    Configuration configurationFor(const ResolvedPackage& package) const {
        return {configuration.target, configuration.release, package.id == testPackage, &package.configuration};
    }
    std::string configurationKey() const;
};
struct LocalPackage { std::filesystem::path root; std::string name; };
struct LocalPackageLayout { std::filesystem::path workspace; std::vector<LocalPackage> packages; };
struct ManifestCompletion { Span replacement; std::string label, text, detail; bool value{}; };

PackageGraph resolvePackages(const std::filesystem::path& directory, PackageOptions options = {});
void configurePackages(PackageGraph& graph, const ConfigurationOptions& options, std::string_view testPackage = {});
void selectPackageInputs(PackageGraph& graph, std::string_view entry = {}, bool verify = true);
ResourceExclusion packageResourceExclusion(const ResolvedPackage& package);
PackageGraph indexPackages(const std::filesystem::path& directory);
std::vector<std::filesystem::path> indexLocalPackageRoots(const std::filesystem::path& directory);
LocalPackageLayout localEntryPackages(const std::filesystem::path& directory);
std::vector<ManifestCompletion> completeManifest(const Source& source, std::size_t offset);
std::optional<Diagnostic> validateManifest(const Source& source);
bool isPackageCommand(std::string_view name);
int packageCommand(const std::vector<std::string_view>& args, AnalysisDiagnostics& diagnostics);
std::string readNativePackageFile(const std::filesystem::path& root, const std::filesystem::path& relative);

}

namespace lyra {
namespace {
namespace fs = std::filesystem;
namespace json = llvm::json;
using std::string;
using std::string_view;
using Strings = std::vector<string>;
using Files = std::map<string, string>;
constexpr auto maxBytes = 64u * 1024u * 1024u;
constexpr auto maxFiles = 8192u;

[[noreturn]] void fail(string code, string message) { throw PackageError{std::move(code), std::move(message)}; }
[[noreturn]] void invalid(const string& message) { fail("LYK0001", message); }
[[noreturn]] void io(const string& message) { fail("LYK0006", message); }

bool letter(char value) { return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || value == '_'; }
bool digit(char value) { return value >= '0' && value <= '9'; }
bool word(char value) { return letter(value) || digit(value); }
bool simpleName(string_view text) {
    return !text.empty() && letter(text.front()) && std::all_of(text.begin() + 1, text.end(), word);
}
bool dependencyAlias(string_view text) {
    return simpleName(text) && text != "self" && text != "std";
}
Strings split(string_view text, char separator) {
    Strings parts;
    for (;;) {
        auto end = text.find(separator);
        parts.emplace_back(text.substr(0, end));
        if (end == string_view::npos) return parts;
        text.remove_prefix(end + 1);
    }
}
void packageName(const string& name) {
    auto parts = split(name, '/');
    auto partName = [](string_view part, std::size_t limit) {
        auto lower = [](char ch) { return ch >= 'a' && ch <= 'z'; };
        return !part.empty() && part.size() <= limit && lower(part.front()) && part.back() != '-' &&
            std::ranges::all_of(part, [&](char ch) { return lower(ch) || digit(ch) || ch == '-'; });
    };
    if (parts.size() != 2 || !partName(parts[0], 39) || !partName(parts[1], 64))
        invalid("无效的包名，需使用小写 scope/name：" + name);
}
bool safeRelative(string_view name) {
    if (name.empty() || name.size() > 2048 || name.find_first_of("\\:<>\"|?*") != string_view::npos || !json::isUTF8(name)) return false;
    for (char ch : name) if (static_cast<unsigned char>(ch) < 32 || ch == 127) return false;
    auto parts = split(name, '/');
    return std::none_of(parts.begin(), parts.end(), [](const string& part) {
        if (part.empty() || part.back() == '.' || part.back() == ' ') return true;
        auto stem = llvm::StringRef(part).split('.').first.rtrim(' ');
        auto device = stem.upper();
        if (device == "CON" || device == "PRN" || device == "AUX" || device == "NUL" || device == "CONIN$" || device == "CONOUT$") return true;
        if (!device.starts_with("COM") && !device.starts_with("LPT")) return false;
        auto suffix = string_view(device).substr(3);
        return (suffix.size() == 1 && suffix.front() >= '1' && suffix.front() <= '9') || suffix == "¹" || suffix == "²" || suffix == "³";
    });
}

string readFile(const fs::path& path) {
    if (!fs::is_regular_file(path)) io("找不到文件：" + pathText(path));
    auto size = fs::file_size(path);
    if (size > maxBytes) io("文件过大：" + pathText(path));
    std::ifstream input(path, std::ios::binary);
    string bytes(size, '\0');
    if (!input || !input.read(bytes.data(), bytes.size()) || input.peek() != std::char_traits<char>::eof() || input.bad()) io("无法完整读取文件：" + pathText(path));
    return bytes;
}

void writeFile(const fs::path& path, string_view bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), bytes.size());
    output.close();
    if (!output) io("写入失败：" + pathText(path));
}

void replaceFile(const fs::path& path, string_view bytes) {
    StagingDirectory scratch(path.parent_path());
    auto temp = scratch.path / "contents";
    writeFile(temp, bytes);
    publishExecutable(temp, path);
}

string hashOf(string_view bytes) {
    return llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(bytes)), true);
}
void validateHash(const string& hash) {
    if (hash.size() != 64 || !std::all_of(hash.begin(), hash.end(), [](char ch) { return digit(ch) || (ch >= 'a' && ch <= 'f'); })) invalid("无效的 SHA-256：" + hash);
}

string render(const json::Value& value) { return llvm::formatv("{0:2}\n", value).str(); }

enum class ManifestScope { Root, Workspace, Dependencies, Dependency, Scripts, Script, Generators, Generator, Macros, Inputs, Native, Archives, Kind, Other };
struct ManifestField { string_view name, detail, initial; ManifestScope scope = ManifestScope::Other; };
constexpr std::array<string_view, 2> packageKinds{"app", "lib"};

std::span<const ManifestField> manifestFields(ManifestScope scope) {
    using enum ManifestScope;
    static constexpr ManifestField root[] = {
        {"name", "小写 scope/name 形式的包名", "\"\""}, {"version", "SemVer 版本", "\"0.1.0\""},
        {"kind", "app 可执行包（默认）；lib 库", "\"app\"", Kind}, {"dependencies", "按简称组织的依赖", "{}", Dependencies},
        {"scripts", "显式运行的本地脚本和产物声明", "{}", Scripts}, {"macroInputs", "按宏名授权的包内只读输入", "{}", Macros},
        {"generate", "按名称声明生成任务", "{}", Generators}, {"cfg", "包级布尔或枚举配置", "{}"},
        {"native", "随包编译的 C/C++ 源码或按目标选择的静态库", "{}", Native},
        {"workspace", "由多个本地包组成的工作区", "{ \"members\": [] }", Workspace},
    };
    static constexpr ManifestField workspace[] = {{"members", "工作区内的包目录", "[]"}};
    static constexpr ManifestField dependency[] = {
        {"name", "依赖的包名", "\"\""}, {"version", "精确版本或 ^SemVer 范围", "\"^0.1.0\""},
        {"path", "本地依赖目录；与 registry 二选一", "\"\""}, {"registry", "依赖的注册中心；与 path 二选一", "\"\""},
    };
    static constexpr ManifestField script[] = {{"command", "显式执行的本地命令", "\"\""}, {"outputs", "包内产物路径列表", "[]"}};
    static constexpr ManifestField generator[] = {
        {"tool", "工具名或包内可执行文件路径", "\"\""}, {"args", "直接传给工具的参数", "[]"},
        {"inputs", "供工具读取的文件或目录", "[]"}, {"outputs", "由任务拥有的文件或目录", "[]"},
        {"publishInputs", "随包发布的生成输入", "[]"}, {"toolDigests", "按执行平台固定工具 SHA-256", "{}"},
        {"sourceMap", "生成源码的可选位置映射", "\"\""}, {"network", "请求网络访问", "false"},
        {"cfg", "启用任务的条件", "\"true\""},
    };
    static constexpr ManifestField native[] = {
        {"sources", "native/ 下的 .c、.cpp、.cc 或 .cxx 源文件", "[]"}, {"headers", "随包分发的 C/C++ 头文件", "[]"},
        {"includeDirs", "native/ 内的附加头文件目录", "[]"}, {"archives", "按目标选择的静态库", "{}", Archives},
        {"when", "按条件叠加原生输入", "[]"},
    };
    static constexpr ManifestField archives[] = {{"windows-x64", "x64 COFF 静态库", "[]"},
        {"linux-x64", "x86-64 ELF 静态库", "[]"}, {"linux-arm64", "AArch64 ELF 静态库", "[]"}};
    switch (scope) {
        case Root: return root;
        case Workspace: return workspace;
        case Dependency: return dependency;
        case Script: return script;
        case Generator: return generator;
        case Native: return native;
        case Archives: return archives;
        default: return {};
    }
}

ManifestScope fieldScope(ManifestScope scope, string_view key) {
    using enum ManifestScope;
    if (scope == Dependencies) return Dependency;
    if (scope == Scripts) return Script;
    if (scope == Generators) return Generator;
    if (scope == Macros) return Inputs;
    auto fields = manifestFields(scope);
    auto field = std::ranges::find(fields, key, &ManifestField::name);
    return field == fields.end() ? Other : field->scope;
}

using FieldPath = std::vector<string>;
using ManifestSites = std::map<FieldPath, Span>;

template<class Validate>
decltype(auto) validateField(const ManifestSites* sites, std::initializer_list<string_view> path, Validate&& validate) {
    try { return validate(); }
    catch (PackageError& error) {
        if (sites && !error.span) {
            FieldPath keys(path.begin(), path.end());
            if (auto site = sites->find(keys); site != sites->end()) error.span = site->second;
            else while (!keys.empty()) {
                keys.pop_back();
                if (auto parent = sites->find(keys); parent != sites->end()) {
                    error.span = Span{parent->second.begin, parent->second.begin + 1};
                    break;
                }
            }
        }
        throw;
    }
}

struct ManifestCursor { std::size_t offset; std::vector<ManifestCompletion> items{}; };
struct ManifestCompleted {};

class ManifestParser : public metadata::JsonObjectParser {
public:
    ManifestParser(string_view input, const string& where, ManifestSites* sites = nullptr, ManifestCursor* cursor = nullptr)
        : JsonObjectParser(input), where(where), sites(sites), cursor(cursor) {}

    json::Object parse() {
        try { return JsonObjectParser::parse(); }
        catch (const metadata::JsonSyntaxError& error) {
            throw PackageError{"LYK0001", where + "：" + error.message, Span{error.span.begin, error.span.end}};
        }
    }

private:
    const string& where;
    ManifestSites* sites;
    ManifestCursor* cursor;

    bool atCursor(Token token) const {
        if (!cursor || cursor->offset < previousEnd()) return false;
        if (cursor->offset <= token.span.begin) return true;
        return (token.kind == 's' || token.kind == 'w') && cursor->offset <= token.span.end;
    }

    void complete(ManifestScope scope, const json::Object* object = nullptr) {
        auto token = current();
        auto offset = cursor->offset;
        auto replace = Span{offset, offset};
        string_view prefix;
        bool colon = token.kind == ':';
        if (token.span.begin <= offset && (token.kind == 's' || token.kind == 'w')) {
            replace = {token.span.begin, token.span.end};
            prefix = text(token).substr(0, offset - replace.begin);
            if (token.kind == 's') {
                if (!prefix.empty()) prefix.remove_prefix(1);
                if (token.closed && offset == replace.end && !prefix.empty()) prefix.remove_suffix(1);
            }
            colon = following().kind == ':';
        }
        auto offer = [&](string_view label, string_view detail, string_view initial, bool value) {
            if (!label.starts_with(prefix) || (object && object->get(label))) return;
            auto insertion = '"' + string(label) + '"';
            if (!value && !colon) insertion += ": " + string(initial);
            cursor->items.push_back({replace, string(label), std::move(insertion), string(detail), value});
        };
        if (scope == ManifestScope::Kind) for (auto kind : packageKinds)
            offer(kind, kind == "app" ? "可执行包（默认）" : "库", {}, true);
        else for (const auto& field : manifestFields(scope)) offer(field.name, field.detail, field.initial, false);
        throw ManifestCompleted{};
    }

    void beginField(const FieldPath& path, const json::Object& object) override {
        if (!atCursor(current())) return;
        auto scope = ManifestScope::Root;
        for (const auto& key : path) scope = fieldScope(scope, key);
        complete(scope, &object);
    }

    void beginValue(const FieldPath& path) override {
        if (atCursor(current()) && path.size() == 1 && fieldScope(ManifestScope::Root, path.front()) == ManifestScope::Kind)
            complete(ManifestScope::Kind);
    }

    void endValue(const FieldPath& path, metadata::JsonSpan span) override {
        if (sites) sites->insert_or_assign(path, Span{span.begin, span.end});
    }
};

json::Object objectFrom(string_view input, const string& where) {
    auto parsed = parseJsonObject(input);
    if (!parsed) invalid(where + "：" + llvm::toString(parsed.takeError()));
    return std::move(*parsed);
}
string required(const json::Object& obj, string_view key, const string& where) {
    if (auto value = obj.getString(key)) return value->str();
    invalid(where + "：缺少字符串字段 " + string(key));
}
const json::Object& asObject(const json::Value& value, const string& where) {
    if (auto obj = value.getAsObject()) return *obj;
    invalid(where + "：应为对象");
}
const json::Array& arrayField(const json::Object& obj, string_view key, const string& where) {
    if (auto array = obj.getArray(key)) return *array;
    invalid(where + "：缺少数组字段 " + string(key));
}
Strings stringList(const json::Object& obj, string_view key, const string& where) {
    Strings items;
    for (const auto& item : arrayField(obj, key, where)) {
        if (!item.getAsString()) invalid(where + "：" + string(key) + " 的元素应是字符串");
        items.push_back(item.getAsString()->str());
    }
    return items;
}

using Version = SemVer;

Version versionOf(const string& text) {
    auto result = parseSemVer(text);
    if (!result) invalid("无效 SemVer：" + text);
    return std::move(*result);
}

struct Range {
    bool caret;
    Version base;
    bool accepts(const Version& ver) const {
        if (!caret) return base.text == ver.text;
        if (base.compare(ver) > 0 || base.major != ver.major) return false;
        if (!ver.pre.empty() && (base.pre.empty() || base.minor != ver.minor || base.patch != ver.patch)) return false;
        return base.major != 0 || (base.minor == ver.minor && (base.minor != 0 || base.patch == ver.patch));
    }
};
Range rangeOf(const string& text) { bool caret = text.starts_with('^'); return {caret, versionOf(text.substr(caret ? 1 : 0))}; }

struct Dependency { string name, range, registry; fs::path path; };
struct Script { string name, command; Strings outputs; };
struct Manifest {
    string name, version;
    std::map<string, Dependency> dependencies;
    std::vector<Script> scripts;
    bool library{};
    std::map<string, std::map<string, fs::path>> macroInputs{};
    NativeDeclaration native{};
    GenerationTasks generation{};
    ConfigurationSchema configuration{};
};

std::string declaredCondition(const json::Object& object, const std::string& where, const ConfiguredPackage& package) {
    auto text = required(object, "cfg", where);
    auto source = sourceText(fromUtf8(where), text, {});
    try { evaluateConfiguration(parseConfigurationPredicate(source), source, {&nativeTarget, false, false, &package}); }
    catch (const Diagnostic& error) { invalid(where + "：" + error.message); }
    return text;
}

GenerationTasks generationFrom(const json::Value& value, const string& where, const ManifestSites* sites, const ConfiguredPackage& config) {
    const auto& entries = validateField(sites, {"generate"}, [&]() -> const json::Object& { return asObject(value, where + ": generate"); });
    GenerationTasks result;
    for (const auto& [key, item] : entries) {
        auto name = key.str();
        auto label = where + "：生成任务 " + name;
        auto field = [&](string_view property, auto validate) { return validateField(sites, {"generate", name, property}, validate); };
        const auto& task = validateField(sites, {"generate", name}, [&]() -> const json::Object& {
            if (!simpleName(name)) invalid(label + " 的名称须是标识符");
            return asObject(item, label);
        });
        GenerationTask definition;
        definition.tool = field("tool", [&] {
            auto tool = required(task, "tool", label);
            auto path = string_view(tool);
            if (path.starts_with("./")) path.remove_prefix(2);
            if (!safeRelative(path)) invalid(label + " 需要工具名或包内可执行文件路径");
            return tool;
        });
        if (task.get("args")) definition.arguments = field("args", [&] {
            auto arguments = stringList(task, "args", label);
            if (std::ranges::any_of(arguments, [](const auto& arg) { return arg.find('\0') != arg.npos; })) invalid(label + " 的参数包含 NUL");
            return arguments;
        });
        auto paths = [&](const char* property, bool output) {
            std::vector<GenerationPath> result;
            if (!task.get(property)) return result;
            return field(property, [&] {
                for (auto path : stringList(task, property, label)) {
                    const bool directory = path.ends_with('/');
                    if (directory) path.pop_back();
                    auto root = llvm::StringRef(path).split('/').first.lower();
                    if (!safeRelative(path) || root == ".lyra" || root == ".git" || root == generationRecordFile ||
                        (output && (root == manifestFile || root == "lyra.lock" || path == "src")))
                        invalid(label + " 包含无效的包内路径：" + path);
                    result.push_back({std::move(path), directory});
                }
                std::ranges::sort(result);
                if (std::ranges::adjacent_find(result, {}, &GenerationPath::path) != result.end()) invalid(label + " 有重复路径");
                return result;
            });
        };
        definition.inputs = paths("inputs", false);
        definition.outputs = paths("outputs", true);
        if (definition.outputs.empty()) field("outputs", [&] { invalid(label + " 至少需要一个产物路径"); });
        if (task.get("publishInputs")) field("publishInputs", [&] {
            for (auto path : stringList(task, "publishInputs", label)) {
                if (path.ends_with('/')) path.pop_back();
                if (std::ranges::find(definition.inputs, path, &GenerationPath::path) == definition.inputs.end() ||
                    !definition.publishInputs.insert(path).second) invalid(label + " 的 publishInputs 必须引用已声明的输入：" + path);
            }
        });
        if (task.get("toolDigests")) field("toolDigests", [&] {
            for (const auto& [target, value] : asObject(*task.get("toolDigests"), label)) {
                auto platform = target.str();
                auto digest = value.getAsString();
                if (!digest || !generationDigest(*digest) || (platform != "windows-x64" && platform != "linux-x64" && platform != "linux-arm64"))
                    invalid(label + " 的工具摘要或平台无效：" + platform);
                definition.toolDigests.emplace(std::move(platform), digest->str());
            }
        });
        if (task.get("network")) definition.network = field("network", [&] {
            auto allowed = task.getBoolean("network");
            if (!allowed) invalid(label + " 的 network 需要布尔值");
            return *allowed;
        });
        if (task.get("sourceMap")) definition.sourceMap = field("sourceMap", [&] {
            auto path = required(task, "sourceMap", label);
            if (!safeRelative(path)) invalid(label + " 的源码映射路径无效");
            return path;
        });
        if (task.get("cfg")) definition.condition = field("cfg", [&] { return declaredCondition(task, label, config); });
        result.emplace(std::move(name), std::move(definition));
    }
    validateField(sites, {"generate"}, [&] {
        try { validateGenerationTasks(result); }
        catch (const Diagnostic& error) { invalid(where + "：" + error.message); }
    });
    return result;
}

std::set<fs::path> nativeFilePaths(const NativeDeclaration& native) {
    std::set<fs::path> result;
    auto include = [&](const NativePackage& inputs) {
        result.insert(inputs.sources.begin(), inputs.sources.end());
        result.insert(inputs.headers.begin(), inputs.headers.end());
        for (const auto& [target, archives] : inputs.archives) result.insert(archives.begin(), archives.end());
    };
    include(native.common);
    for (const auto& item : native.when) include(item.inputs);
    return result;
}

void validateNativeFile(const fs::path& root, const fs::path& relative) {
    for (auto path = relative; !path.empty(); path = path.parent_path())
        if (linkLike(root / path)) invalid("原生输入不能沿符号链接读取：" + pathText(root / path));
    if (!fs::is_regular_file(root / relative)) io("找不到已声明的原生输入：" + pathText(root / relative));
}

Manifest manifestFromObject(const json::Object& obj, const string& where, const ManifestSites* sites = nullptr) {
    auto name = validateField(sites, {"name"}, [&] { auto value = required(obj, "name", where); packageName(value); return value; });
    auto version = validateField(sites, {"version"}, [&] { auto value = required(obj, "version", where); versionOf(value); return value; });
    Manifest manifest{std::move(name), std::move(version), {}, {}};
    if (obj.get("kind")) validateField(sites, {"kind"}, [&] {
        auto kind = required(obj, "kind", where);
        if (std::ranges::find(packageKinds, kind) == packageKinds.end()) invalid(where + "：kind 只能是 app 或 lib");
        manifest.library = kind == "lib";
    });
    if (auto cfg = obj.get("cfg")) {
        const auto& entries = validateField(sites, {"cfg"}, [&]() -> const json::Object& { return asObject(*cfg, where + ": cfg"); });
        for (const auto& [key, raw] : entries) {
            auto name = key.str();
            validateField(sites, {"cfg", name}, [&] {
                if (!customConfigurationKey(name)) invalid(where + "：cfg 键无效或保留：" + name);
                if (auto initial = raw.getAsBoolean()) {
                    manifest.configuration.emplace(name, ConfigurationOption{{}, *initial ? "true" : "false"});
                    return;
                }
                auto label = where + ": cfg." + name;
                const auto& enumeration = asObject(raw, label);
                ConfigurationOption option;
                for (const auto& value : stringList(enumeration, "values", label))
                    if (value.empty() || value.contains('\0') || !option.values.insert(value).second)
                        invalid(label + "：cfg 枚举值必须非空且互不重复");
                option.initial = required(enumeration, "default", label);
                if (!option.values.contains(option.initial)) invalid(label + "：默认值必须属于 values");
                manifest.configuration.emplace(name, std::move(option));
            });
        }
    }
    if (auto value = obj.get("dependencies")) {
        auto& dependencies = validateField(sites, {"dependencies"}, [&]() -> const json::Object& { return asObject(*value, where + ": dependencies"); });
        for (const auto& [key, item] : dependencies) {
            auto alias = key.str(); auto location = where + ": dependencies." + alias;
            auto field = [&](string_view name, auto validate) { return validateField(sites, {"dependencies", alias, name}, validate); };
            validateField(sites, {"dependencies", alias}, [&] {
                if (!dependencyAlias(alias)) invalid(location + "：依赖简称须是标识符，self 和 std 为保留根名");
                const auto& dep = asObject(item, location);
                auto name = field("name", [&] { auto value = required(dep, "name", location); packageName(value); return value; });
                auto range = field("version", [&] { auto value = required(dep, "version", location); rangeOf(value); return value; });
                Dependency dependency{std::move(name), std::move(range), {}, {}};
                if (dep.get("path")) field("path", [&] {
                    auto path = required(dep, "path", location);
                    if (path.empty() || path.find('\0') != string::npos) invalid(location + "：无效本地路径");
                    dependency.path = fromUtf8(path);
                });
                if (dep.get("registry")) field("registry", [&] {
                    dependency.registry = required(dep, "registry", location);
                    if (dependency.registry.empty()) invalid(location + "：注册中心为空");
                });
                if (dependency.path.empty() == dependency.registry.empty()) invalid(location + "：必须指定 path 或 registry 其中一个");
                manifest.dependencies.emplace(alias, std::move(dependency));
            });
        }
    }
    if (auto value = obj.get("scripts")) {
        auto& scripts = validateField(sites, {"scripts"}, [&]() -> const json::Object& { return asObject(*value, where + ": scripts"); });
        for (const auto& [key, item] : scripts) {
            auto name = key.str();
            validateField(sites, {"scripts", name}, [&] {
                const auto& desc = asObject(item, where + ": scripts." + name);
                auto command = validateField(sites, {"scripts", name, "command"}, [&] { return required(desc, "command", where); });
                Script script{name, std::move(command), {}};
                if (desc.get("outputs")) validateField(sites, {"scripts", name, "outputs"}, [&] {
                    script.outputs = stringList(desc, "outputs", where);
                    for (std::size_t index = 0; index < script.outputs.size(); ++index) if (!safeRelative(script.outputs[index]))
                        validateField(sites, {"scripts", name, "outputs", std::to_string(index)}, [&] { invalid(where + "：脚本产物必须是包内相对路径"); });
                });
                manifest.scripts.push_back(std::move(script));
            });
        }
    }
    ConfiguredPackage configuration{manifest.configuration};
    if (auto value = obj.get("generate")) manifest.generation = generationFrom(*value, where, sites, configuration);
    if (auto macros = obj.get("macroInputs")) {
        auto& entries = validateField(sites, {"macroInputs"}, [&]() -> const json::Object& { return asObject(*macros, where + ": macroInputs"); });
        for (const auto& [nameKey, inputs] : entries) {
            auto name = nameKey.str();
            auto& granted = manifest.macroInputs[name];
            auto& inputFields = validateField(sites, {"macroInputs", name}, [&]() -> const json::Object& { return asObject(inputs, where + ": macroInputs." + name); });
            for (const auto& [key, file] : inputFields) {
                auto alias = key.str();
                validateField(sites, {"macroInputs", name, alias}, [&] {
                    auto path = file.getAsString();
                    if (!path || !safeRelative(path->str())) invalid(where + "：宏输入必须是包内相对文件路径");
                    granted.emplace(alias, fromUtf8(path->str()));
                });
            }
        }
    }
    if (auto value = obj.get("native")) {
        const auto& native = validateField(sites, {"native"}, [&]() -> const json::Object& { return asObject(*value, where + ": native"); });
        auto readInputs = [&](const json::Object& section, NativePackage& output, std::optional<string_view> row = {}) {
            auto field = [&](string_view key, auto validate) -> decltype(auto) {
                if (row) return validateField(sites, {"native", "when", *row, key}, validate);
                return validateField(sites, {"native", key}, validate);
            };
            auto paths = [&](const json::Object& object, string_view key, std::vector<fs::path>& out, auto accept) {
                if (!object.get(key)) return;
                std::set<fs::path> unique;
                for (const auto& name : stringList(object, key, where)) {
                    if (!safeRelative(name) || (!name.starts_with("native/") && !(key == "includeDirs" && name == "native")))
                        invalid(where + "：原生输入必须是 native/ 下的包内路径：" + name);
                    auto path = fromUtf8(name);
                    if (!accept(path) || !unique.insert(path).second) invalid(where + "：无效或重复的原生输入：" + name);
                    out.push_back(std::move(path));
                }
            };
            auto known = manifestFields(ManifestScope::Native);
            for (const auto& [key, value] : section) {
                if (row ? key == "cfg" : key == "when") continue;
                if (key == "when" || std::ranges::find(known, key.str(), &ManifestField::name) == known.end())
                    field(key.str(), [&] { invalid(where + "：未知的原生清单字段：" + key.str()); });
            }
            auto any = [](const fs::path&) { return true; };
            field("sources", [&] { paths(section, "sources", output.sources, [](const auto& path) { return nativeSourceLanguage(path).has_value(); }); });
            field("headers", [&] { paths(section, "headers", output.headers, any); });
            field("includeDirs", [&] { paths(section, "includeDirs", output.includeDirs, any); });
            if (auto archives = section.get("archives")) field("archives", [&] {
                for (const auto& [key, value] : asObject(*archives, where + ": native.archives")) {
                    auto target = key.str();
                    if (!findTarget(target)) invalid(where + "：未知的静态库目标：" + target);
                    paths(*archives->getAsObject(), target, output.archives[target], [&](const auto& path) {
                        return path.extension() == ".a" || (target == "windows-x64" && path.extension() == ".lib");
                    });
                }
            });
        };
        readInputs(native, manifest.native.common);
        if (native.get("when")) {
            const auto& clauses = validateField(sites, {"native", "when"}, [&]() -> const json::Array& { return arrayField(native, "when", where); });
            for (std::size_t index = 0; index < clauses.size(); ++index) {
                auto row = std::to_string(index);
                const auto& section = validateField(sites, {"native", "when", row}, [&]() -> const json::Object& {
                    return asObject(clauses[index], where + ": native.when");
                });
                auto condition = validateField(sites, {"native", "when", row, "cfg"}, [&] { return declaredCondition(section, where, configuration); });
                auto& item = manifest.native.when.emplace_back(ConditionalNative{std::move(condition), {}});
                readInputs(section, item.inputs, row);
            }
        }
    }
    return manifest;
}

Manifest manifestFrom(string_view bytes, const string& where) {
    return manifestFromObject(ManifestParser(bytes, where).parse(), where);
}

Files collect(const fs::path& root) {
    Files files;
    std::size_t size = 0;
    auto include = [&](const fs::path& path) {
        auto name = pathText(path.lexically_relative(root));
        if (files.contains(name)) return;
        if (linkLike(path) || !safeRelative(name) || !fs::is_regular_file(path)) invalid("源码包包含非普通文件或无效路径：" + pathText(path));
        if (fs::file_size(path) + size > maxBytes || files.size() >= maxFiles) invalid("源码包超过大小或文件数限制：" + pathText(root));
        auto bytes = readFile(path);
        size += bytes.size();
        files.emplace(std::move(name), std::move(bytes));
    };
    include(root / manifestFile);
    if (!fs::is_directory(root / "src") || linkLike(root / "src")) invalid("缺少普通 src 目录：" + pathText(root));
    for (const auto& entry : fs::recursive_directory_iterator(root / "src")) {
        if (linkLike(entry.path()) || !entry.is_directory()) include(entry.path());
    }
    auto manifest = manifestFrom(files.at(manifestFile), pathText(root / manifestFile));
    for (const auto& [macro, inputs] : manifest.macroInputs) for (const auto& [key, path] : inputs) {
        auto name = pathText(path);
        if (!name.starts_with("src/") && !name.starts_with("inputs/")) invalid("可发布的宏输入须放在 src/ 或 inputs/：" + name);
        for (auto parent = path.parent_path(); !parent.empty(); parent = parent.parent_path()) if (linkLike(root / parent)) invalid("宏输入目录不能是符号链接：" + pathText(parent));
        include(root / path);
    }
    for (const auto& path : nativeFilePaths(manifest.native)) { validateNativeFile(root, path); include(root / path); }
    return files;
}

constexpr string_view archiveMagic = "LYRA-PACK-1\n";
constexpr char embeddedEntry[] = ".lyra/resources-v1";

void length(string& output, std::size_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) output.push_back(static_cast<char>((value >> shift) & 255));
}

struct ArchiveReader {
    string_view bytes, where;
    string_view take(std::size_t size) {
        if (size > bytes.size()) invalid(string(where) + "：源码包条目截断");
        auto part = bytes.substr(0, size);
        bytes.remove_prefix(size);
        return part;
    }
    std::uint32_t size() {
        std::uint32_t result = 0;
        for (unsigned char ch : take(4)) result = (result << 8) | ch;
        return result;
    }
};

ResourceTree collectResources(const fs::path& root, const Files& files, const ConfigurationSchema& configuration) {
    ResourceTree resources;
    for (const auto& [name, body] : files) {
        if (!name.starts_with("src/") || !name.ends_with(".ly") || body.find('#') == body.npos || body.find("embed") == body.npos) continue;
        auto parents = fromUtf8(name).parent_path();
        if (std::ranges::any_of(parents, [](const auto& part) { return pathText(part).starts_with('.'); })) continue;
        auto source = sourceText(root / fromUtf8(name), body, {});
        Module syntax;
        std::vector<ExpressionExpansion> macros;
        parseFile(syntax, source, 0, &macros);
        for (const auto& embed : publicationEmbeds(syntax, source, configuration)) {
            auto selected = selectResources(root, nullptr, source, embed);
            for (auto& [path, bytes] : selected) {
                auto found = files.find(path);
                if (found != files.end() && (!bytes || found->second != *bytes)) io("打包期间嵌入资源发生变化：" + path);
                auto [item, inserted] = resources.try_emplace(path, bytes);
                if (!inserted && (bool(bytes) != bool(item->second) || (bytes && *bytes != *item->second)))
                    io("打包期间嵌入资源发生变化：" + path);
            }
        }
    }
    return resources;
}

string archiveResources(const ResourceTree& resources) {
    if (resources.size() > maxFiles) invalid("源码包包含过多嵌入资源");
    string result;
    for (const auto& [name, bytes] : resources) {
        if (result.size() + name.size() + (bytes ? bytes->size() : 0) + 8 > maxBytes) invalid("源码包超过 64 MiB");
        length(result, name.size());
        length(result, bytes ? bytes->size() : std::numeric_limits<std::uint32_t>::max());
        result += name;
        if (bytes) result += *bytes;
    }
    return result;
}

std::shared_ptr<ResourceTree> unpackResources(string_view bytes, const string& where) {
    auto tree = std::make_shared<ResourceTree>();
    ArchiveReader reader{bytes, where};
    while (!reader.bytes.empty()) {
        const auto pathSize = reader.size(), dataSize = reader.size();
        string path(reader.take(pathSize));
        if (!resourcePath(path) || tree->size() >= maxFiles || (!tree->empty() && path <= tree->rbegin()->first))
            invalid(where + "：无效、重复或未排序的嵌入资源路径：" + path);
        for (auto slash = path.find('/'); slash != path.npos; slash = path.find('/', slash + 1)) {
            auto parent = tree->find(string_view(path).substr(0, slash));
            if (parent != tree->end() && parent->second) invalid(where + "：嵌入资源文件与目录重名：" + parent->first);
        }
        tree->emplace(std::move(path), dataSize == std::numeric_limits<std::uint32_t>::max() ? nullptr
            : std::make_shared<const string>(reader.take(dataSize)));
    }
    return tree;
}

string archiveOf(const Files& files) {
    if (files.size() > maxFiles) invalid("源码包包含过多文件");
    string archive(archiveMagic);
    for (const auto& [path, bytes] : files) {
        length(archive, path.size()); length(archive, bytes.size()); archive += path; archive += bytes;
        if (archive.size() > maxBytes) invalid("源码包超过 64 MiB");
    }
    return archive;
}

Files unpack(string_view bytes, const string& where) {
    if (!bytes.starts_with(archiveMagic)) invalid(where + "：无效源码包格式");
    bytes.remove_prefix(archiveMagic.size());
    ArchiveReader reader{bytes, where};
    Files files;
    while (!reader.bytes.empty()) {
        auto pathSize = reader.size(); auto dataSize = reader.size();
        string path(reader.take(pathSize));
        if (!safeRelative(path) || ((path.starts_with(".lyra/") || path.starts_with(".git/")) && path != embeddedEntry)) invalid(where + "：无效归档路径 " + path);
        if (files.size() >= maxFiles || (!files.empty() && path <= files.rbegin()->first)) invalid(where + "：过多、重复或未排序的源码条目");
        files.emplace(std::move(path), string(reader.take(dataSize)));
    }
    if (!files.contains(manifestFile)) invalid(where + "：缺少包清单");
    auto manifest = manifestFrom(files.at(manifestFile), where);
    std::set<string> grants;
    for (const auto& [macro, inputs] : manifest.macroInputs) for (const auto& [key, path] : inputs) {
        auto name = pathText(path);
        if (!files.contains(name)) invalid(where + "：归档缺少声明的宏输入：" + name);
        grants.insert(std::move(name));
    }
    for (const auto& path : nativeFilePaths(manifest.native)) {
        auto name = pathText(path);
        if (!files.contains(name)) invalid(where + "：归档缺少声明的原生输入：" + name);
        grants.insert(std::move(name));
    }
    for (const auto& [task, definition] : manifest.generation) {
        for (const auto& input : definition.inputs) if (definition.publishInputs.contains(input.path))
            for (const auto& [name, body] : files) if (generationOutputContains(input, name)) grants.insert(name);
    }
    for (const auto& [name, body] : files) {
        if (name.starts_with("inputs/") && !grants.contains(name)) invalid(where + "：归档包含未声明的宏输入：" + name);
        if (name.starts_with("native/") && !grants.contains(name)) invalid(where + "：归档包含未声明的原生输入：" + name);
        if (name != manifestFile && name != embeddedEntry && name != generationRecordFile && !name.starts_with("src/") &&
            !grants.contains(name)) invalid(where + "：归档包含未声明的磁盘输入：" + name);
        for (auto prefix = fromUtf8(name).parent_path(); !prefix.empty(); prefix = prefix.parent_path()) if (files.contains(pathText(prefix))) invalid(where + "：文件与目录重名：" + pathText(prefix));
    }
    return files;
}

string localSource(const fs::path& root, const fs::path& workspace) {
    auto relative = root.lexically_relative(workspace);
    return "path:" + pathText(relative.empty() ? root : relative);
}
string identity(const string& source, const string& name) { return source + "|" + name; }

[[noreturn]] void metadataMismatch(const string& label, string_view reason) {
    fail("metadata_mismatch", label + "：" + string(reason));
}

void validateTimestamp(const string& text, const string& where) {
    auto value = [&](std::size_t index, std::size_t length) {
        auto digits = string_view(text).substr(index, length);
        if (!std::ranges::all_of(digits, digit)) invalid(where + "：时间戳需要 RFC 3339 UTC 格式");
        unsigned result = 0;
        for (char ch : digits) result = result * 10 + ch - '0';
        return result;
    };
    if (text.size() != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' ||
        text[16] != ':' || text[19] != 'Z') invalid(where + "：时间戳需要 RFC 3339 UTC 格式");
    std::chrono::year_month_day date{std::chrono::year(static_cast<int>(value(0, 4))),
        std::chrono::month(value(5, 2)), std::chrono::day(value(8, 2))};
    if (!date.ok() || value(11, 2) > 23 || value(14, 2) > 59 || value(17, 2) > 60)
        invalid(where + "：无效的 RFC 3339 UTC 时间戳");
}

string timestampNow() {
    auto now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    if (gmtime_s(&utc, &now) != 0) io("无法取得 UTC 时间");
#else
    if (!gmtime_r(&now, &utc)) io("无法取得 UTC 时间");
#endif
    char result[21]{};
    if (std::strftime(result, sizeof(result), "%Y-%m-%dT%H:%M:%SZ", &utc) != 20) io("无法格式化 UTC 时间");
    return result;
}

std::size_t characters(string_view text) {
    return std::ranges::count_if(text, [](unsigned char ch) { return (ch & 0xc0) != 0x80; });
}

enum class ReleaseStatus { Active, Yanked, Banned };

ReleaseStatus statusOf(const json::Object& object, const string& where) {
    auto status = required(object, "status", where);
    if (status == "active") return ReleaseStatus::Active;
    if (status == "yanked") return ReleaseStatus::Yanked;
    if (status == "banned") return ReleaseStatus::Banned;
    fail("invalid_metadata", where + "：未知发布状态 " + status);
}

struct Record { Version version; string hash; ReleaseStatus status; string banReason; };

std::vector<Record> recordsFrom(const json::Object& summary, const string& where, const string& name) {
    if (summary.getInteger("schema") != 1) fail("invalid_metadata", where + "：不支持的包摘要 schema");
    if (required(summary, "name", where) != name) metadataMismatch(where, "包摘要的包名不匹配");
    validateTimestamp(required(summary, "updatedAt", where), where);
    std::vector<Record> records;
    std::set<string> seen;
    for (const auto& value : arrayField(summary, "versions", where)) {
        const auto& obj = asObject(value, where); auto version = versionOf(required(obj, "version", where));
        auto hash = required(obj, "sha256", where); validateHash(hash);
        if (!seen.insert(version.text).second) invalid(where + "：重复发布版本：" + version.text);
        validateTimestamp(required(obj, "publishedAt", where), where);
        auto status = statusOf(obj, where);
        string reason;
        if (status == ReleaseStatus::Yanked) validateTimestamp(required(obj, "yankedAt", where), where);
        if (status == ReleaseStatus::Banned) {
            validateTimestamp(required(obj, "bannedAt", where), where);
            reason = required(obj, "banReason", where);
            if (characters(reason) > 500) invalid(where + "：封禁原因超过 500 字符");
        }
        records.push_back({std::move(version), std::move(hash), status, std::move(reason)});
    }
    std::sort(records.begin(), records.end(), [](const Record& left, const Record& right) {
        return left.version.compare(right.version) > 0;
    });
    return records;
}

struct PublishedDependency {
    string name, range, registry;
    auto operator<=>(const PublishedDependency&) const = default;
};

string publishedRegistry(string_view registry, const string& label) {
    if (registry == "self") return "self";
    auto source = normalizeRegistry(registry, {});
    if (!isNetworkRegistry(source)) invalid(label + "：发布包的依赖须指定 self 或 HTTP(S) 注册中心");
    return source;
}

std::set<PublishedDependency> publishedDependencies(const Manifest& manifest) {
    std::set<PublishedDependency> dependencies;
    for (const auto& [alias, dep] : manifest.dependencies) {
        auto label = manifest.name + " 的依赖 " + alias;
        if (!dep.path.empty()) invalid(label + "：发布包不能包含本地路径依赖");
        dependencies.insert({dep.name, dep.range, publishedRegistry(dep.registry, label)});
    }
    return dependencies;
}

void validateHttpsLink(string_view url, const string& where) {
    auto pathStart = url.find_first_of("/?#", 8);
    if (!url.starts_with("https://") || url.size() <= 8 ||
        std::ranges::any_of(url, [](unsigned char ch) { return ch <= 32 || ch == 127 || ch == '\\'; }))
        invalid(where + "：展示链接须为绝对 HTTPS URL");
    normalizeRegistry(url.substr(0, pathStart), {});
}

void validateDisplay(const json::Object& fields, const string& where) {
    if (fields.get("description") && characters(required(fields, "description", where)) > 500) invalid(where + "：描述超过 500 字符");
    if (fields.get("license")) {
        auto license = required(fields, "license", where);
        if (license.empty() || characters(license) > 64) invalid(where + "：许可证须为至多 64 字符的 SPDX 表达式");
    }
    if (fields.get("keywords")) {
        auto keywords = stringList(fields, "keywords", where);
        if (keywords.size() > 10 || std::ranges::any_of(keywords, [](const string& keyword) { return characters(keyword) > 32; }))
            invalid(where + "：关键词最多 10 个，每项最多 32 字符");
    }
    for (auto key : {"repository", "homepage"}) if (fields.get(key)) validateHttpsLink(required(fields, key, where), where);
}

string base64url(llvm::ArrayRef<std::uint8_t> bytes) {
    auto text = llvm::encodeBase64(bytes);
    std::ranges::replace(text, '+', '-');
    std::ranges::replace(text, '/', '_');
    text.erase(text.find_last_not_of('=') + 1);
    return text;
}

std::vector<char> signatureBytes(string_view encoded, std::size_t size, const string& label) {
    if (encoded.size() != (size * 8 + 5) / 6 || !std::ranges::all_of(encoded, [](char ch) { return word(ch) || ch == '-'; }))
        fail("invalid_signature", label + "：无效的 Ed25519 base64url 字段");
    string padded(encoded);
    std::ranges::replace(padded, '-', '+');
    std::ranges::replace(padded, '_', '/');
    padded.append((4 - padded.size() % 4) % 4, '=');
    std::vector<char> bytes;
    if (auto error = llvm::decodeBase64(padded, bytes)) {
        llvm::consumeError(std::move(error));
        fail("invalid_signature", label + "：无效的 Ed25519 base64url 字段");
    }
    if (bytes.size() != size || base64url(llvm::arrayRefFromStringRef(string_view(bytes.data(), bytes.size()))) != encoded)
        fail("invalid_signature", label + "：非规范的 Ed25519 base64url 字段");
    return bytes;
}

bool verifySignatures(const json::Object& fields, const string& name, const string& version, const string& hash, bool requiredSignature) {
    const auto* signatures = fields.getArray("signatures");
    auto label = name + "@" + version;
    if (fields.get("signatures") && !signatures) fail("invalid_signature", label + "：signatures 须为数组");
    if (!signatures || signatures->empty()) {
        if (requiredSignature) fail("signature_required", label + "：注册中心要求有效的发布者签名");
        return false;
    }
    auto message = "lyra-release-v1\n" + name + "\n" + version + "\n" + hash + "\n";
    for (const auto& value : *signatures) {
        const auto& record = asObject(value, label);
        if (required(record, "algorithm", label) != "ed25519") fail("invalid_signature", label + "：不支持的签名算法");
        auto key = signatureBytes(required(record, "publicKey", label), 32, label);
        auto signature = signatureBytes(required(record, "sig", label), 64, label);
        string_view rawKey(key.data(), key.size());
        if (required(record, "keyid", label) != base64url(llvm::SHA256::hash(llvm::arrayRefFromStringRef(rawKey))) ||
            !verifyRegistrySignature(rawKey, string_view(signature.data(), signature.size()), message))
            fail("invalid_signature", label + "：发布者签名校验失败");
    }
    return true;
}

struct Readme { string hash; std::size_t bytes; };
struct Release {
    std::set<PublishedDependency> dependencies;
    std::optional<Readme> readme;
    bool library, signatureVerified, yanked;
};

Release releaseFrom(const json::Object& object, const string& name, const Record& record, const RegistryDiscovery& discovery) {
    auto label = name + "@" + record.version.text;
    if (object.getInteger("schema") != 1) fail("invalid_metadata", label + "：不支持的版本文档 schema");
    if (required(object, "name", label) != name || required(object, "version", label) != record.version.text ||
        required(object, "sha256", label) != record.hash) metadataMismatch(label, "包摘要与版本文档不一致");
    auto kind = required(object, "kind", label);
    if (kind != "app" && kind != "lib") invalid(label + "：版本文档 kind 须为 app 或 lib");
    validateTimestamp(required(object, "publishedAt", label), label);
    if (auto display = object.get("display")) validateDisplay(asObject(*display, label), label);
    Release release{{}, {}, kind == "lib", verifySignatures(object, name, record.version.text, record.hash, discovery.signaturesRequired),
                    record.status == ReleaseStatus::Yanked};
    for (const auto& value : arrayField(object, "dependencies", label)) {
        const auto& item = asObject(value, label);
        auto dependency = required(item, "name", label); packageName(dependency);
        auto range = required(item, "range", label); rangeOf(range);
        release.dependencies.insert({std::move(dependency), std::move(range), publishedRegistry(required(item, "registry", label), label)});
    }
    if (auto entry = object.get("readme")) {
        const auto& readme = asObject(*entry, label);
        if (required(readme, "path", label) != "readme.md") invalid(label + "：无效的 README 路径");
        auto hash = required(readme, "sha256", label); validateHash(hash);
        auto bytes = readme.getInteger("bytes");
        if (!bytes || *bytes < 0) invalid(label + "：README bytes 须为非负整数");
        if (static_cast<std::uint64_t>(*bytes) > discovery.readmeBytes) fail("readme_too_large", label + "：README 超过中心限制");
        release.readme = Readme{std::move(hash), static_cast<std::size_t>(*bytes)};
    }
    return release;
}

struct Request { string source, name, range; fs::path path; string alias{}; };
struct LocalInput {
    Manifest manifest;
    fs::path root;
    std::shared_ptr<const ResourceTree> resources{};
    std::shared_ptr<const GenerationState> generation{};
    std::shared_ptr<const std::string> generationRecord{};
};
struct Node { string name, version, source, hash; std::variant<LocalInput, Release> input; };
struct LockedNode {
    string source, name, version, hash;
    Strings dependencies;
    bool operator==(const LockedNode&) const = default;
};
struct LockGraph {
    std::map<string, string> members;
    std::map<string, LockedNode> packages;
    bool operator==(const LockGraph&) const = default;
};

constexpr auto writePermissions = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;

void makeReadOnly(const fs::path& root) {
    for (const auto& entry : fs::recursive_directory_iterator(root))
        fs::permissions(entry.path(), fs::perms::owner_read | (entry.is_directory() ? fs::perms::owner_exec : fs::perms::none));
    fs::permissions(root, fs::perms::owner_read | fs::perms::owner_exec);
}

void removeCachedTree(const fs::path& root) {
    if (linkLike(root)) { fs::remove(root); return; }
    if (fs::is_directory(root)) {
        fs::permissions(root, fs::perms::owner_write, fs::perm_options::add);
        for (const auto& entry : fs::directory_iterator(root)) removeCachedTree(entry.path());
    } else if constexpr (windows) {
        if (fs::exists(root)) fs::permissions(root, fs::perms::owner_write, fs::perm_options::add);
    }
    fs::remove(root);
}

constexpr char sourceCacheMarker[] = ".lyra/verified";

bool expandedMatches(const fs::path& root, const Files& files, const string& hash) {
    if (linkLike(root) || !fs::is_directory(root)) return false;
    auto marker = root / sourceCacheMarker;
    if (linkLike(marker) || !fs::is_regular_file(marker) || fs::file_size(marker) != 130 ||
        readFile(marker) != hash + "\n" + hashOf(files.at(manifestFile)) + "\n") return false;
    if ((fs::status(root).permissions() & writePermissions) != fs::perms::none) return false;
    std::size_t count = 0;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (linkLike(entry.path()) || (entry.status().permissions() & writePermissions) != fs::perms::none) return false;
        if (entry.is_directory() || entry.path() == marker) continue;
        auto file = files.find(pathText(entry.path().lexically_relative(root)));
        if (file == files.end() || !entry.is_regular_file() || entry.file_size() != file->second.size() ||
            readFile(entry.path()) != file->second) return false;
        ++count;
    }
    return count == files.size();
}

void publishArtifact(const fs::path& destination, string_view bytes) {
    StagingDirectory staging(destination.parent_path());
    auto file = staging.path / "artifact";
    writeFile(file, bytes);
    if constexpr (!windows) fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);
    publishExecutable(file, destination);
}

string dependencyErrorCode(const RegistryError& error) {
    if (error.retryExhausted) return "LYK0014";
    if (error.code == "offline_missing") return "LYK0009";
    if (error.code == "cache_corrupt") return "LYK0011";
    if (error.code == "package_not_found" || error.code == "version_not_found") return "LYK0002";
    if (error.code == "digest_mismatch" || error.code == "metadata_mismatch" ||
        error.code == "invalid_signature" || error.code == "signature_required") return "LYK0005";
    if (error.code == "registry_invalid" || error.code == "invalid_metadata" || error.code == "protocol_unsupported") return "LYK0015";
    if (error.httpStatus == 401 || error.httpStatus == 403 || error.code == "unavailable" || error.code == "authentication_required") return "LYK0010";
    if (error.code.starts_with("LYK")) return error.code;
    return "LYK0006";
}

PackageError dependencyError(const RegistryError& error) {
    return {dependencyErrorCode(error), error.message, {}, {}, {}, {}, ProtocolDetail{error.code, error.httpStatus}};
}

void mapDependencyError(PackageError& error) {
    if (!error.code.starts_with("LYK")) {
        error.protocolDetail = ProtocolDetail{error.code};
        error.code = dependencyErrorCode({error.code, error.message});
    }
}

struct Store {
    fs::path workspace;
    PackageOptions options;
    RegistryClient registry;
    std::map<string, std::vector<Record>> summaries;
    std::map<string, Node> nodes;
    LockGraph lock;
    std::optional<Request> updateTarget;
    string targetVersion;
    std::set<string> fixedVersions;
    std::map<fs::path, string> originalManifests, replacements;
    std::set<fs::path> inputs;
    std::vector<std::shared_ptr<FileLock>> leases;

    explicit Store(fs::path root, PackageOptions settings)
        : workspace(std::move(root)), options(settings), registry(options.offline, options.readOnly) {}

    const std::vector<Record>& records(const Request& request) {
        auto id = identity(request.source, request.name);
        if (auto found = summaries.find(id); found != summaries.end()) return found->second;
        inputs.insert(registry.discoveryPath(request.source));
        auto resource = registry.summary(request.source, request.name);
        inputs.insert(resource.path);
        auto records = recordsFrom(objectFrom(resource.bytes, id), id, request.name);
        registry.verified(resource);
        return summaries.emplace(id, std::move(records)).first->second;
    }

    const Node& local(const fs::path& directory) {
        auto root = fs::canonical(directory); auto key = "local:" + pathText(root);
        if (auto found = nodes.find(key); found != nodes.end()) return found->second;
        auto file = root / manifestFile;
        auto [original, inserted] = originalManifests.try_emplace(file, readFile(file));
        auto replacement = replacements.find(file);
        const auto& contents = replacement == replacements.end() ? original->second : replacement->second;
        auto manifest = manifestFrom(contents, pathText(file));
        return nodes.emplace(key, Node{manifest.name, manifest.version, localSource(root, workspace), hashOf(contents),
            LocalInput{std::move(manifest), std::move(root)}}).first->second;
    }

    const Node& released(const Request& request, const Record& record) {
        auto id = identity(request.source, request.name);
        auto key = id + "@" + record.version.text;
        if (auto found = nodes.find(key); found != nodes.end()) return found->second;
        auto resource = registry.version(request.source, request.name, record.version.text, record.hash);
        inputs.insert(resource.path);
        auto release = releaseFrom(objectFrom(resource.bytes, key), request.name, record, registry.discover(request.source));
        registry.verified(resource);
        return nodes.emplace(key, Node{request.name, record.version.text, request.source, record.hash, std::move(release)}).first->second;
    }

    LocalInput materialize(const Node& node, bool readmes, bool repair = false) {
        if (const auto* local = std::get_if<LocalInput>(&node.input)) return *local;
        const auto& release = std::get<Release>(node.input);
        auto label = identity(node.source, node.name) + "@" + node.version;
        auto paths = registry.contentPaths(node.source, node.hash, !options.readOnly);
        inputs.insert(paths.sources / sourceCacheMarker);
        inputs.insert(paths.artifact);
        std::optional<FileLock> writer;
        if (!options.readOnly) writer.emplace(paths.writer, FileLockMode::Exclusive);
        auto lease = std::make_shared<FileLock>(paths.lease, FileLockMode::Shared, !options.readOnly);
        if (options.readOnly && (!lease->acquired() || !fs::is_directory(paths.sources)))
            throw RegistryError{"offline_missing", "缺少已展开的依赖，请运行 lyra fetch：" + label + " sha256=" + node.hash, paths.sources};
        auto artifact = registry.artifact(node.source, node.name, node.version, node.hash, paths, repair);
        if (hashOf(artifact) != node.hash) fail("digest_mismatch", label + " 的源码包 SHA-256 不匹配：" + node.hash);
        auto files = unpack(artifact, label);
        auto entry = files.extract(embeddedEntry);
        auto resources = unpackResources(entry.empty() ? string_view{} : string_view(entry.mapped()), label);
        for (const auto& [path, body] : files) if (auto resource = resources->find(path); resource != resources->end()) {
            if (!resource->second || *resource->second != body) invalid(label + "：文件与归档资源不一致：" + path);
        }
        auto manifest = manifestFrom(files.at(manifestFile), label);
        auto provenance = files.extract(generationRecordFile);
        std::shared_ptr<const GenerationState> generation;
        std::shared_ptr<const std::string> generationRecord;
        if (!manifest.generation.empty() || !provenance.empty()) {
            if (manifest.generation.empty() || provenance.empty()) invalid(label + "：源码包的生成任务和来源记录不匹配");
            generationRecord = std::make_shared<const std::string>(std::move(provenance.mapped()));
            generation = std::make_shared<const GenerationState>(GenerationState{std::move(manifest.generation), {}});
            auto generatedSource = [&](string_view path) {
                return path.starts_with("src/") && path.ends_with(".ly") && generationOwner(generation->tasks, path);
            };
            for (const auto& [path, body] : files) if (generatedSource(path)) {
                auto found = resources->find(path);
                if (found == resources->end() || !found->second || *found->second != body) invalid(label + "：生成源码与归档记录不符：" + path);
            }
            for (const auto& [path, body] : *resources)
                if (body && generatedSource(path) && !files.contains(path)) invalid(label + "：缺少生成源码：" + path);
        }
        if (manifest.name != node.name || manifest.version != node.version || manifest.library != release.library)
            metadataMismatch(label, "归档清单的包名、版本或 kind 与版本文档不一致");
        if (publishedDependencies(manifest) != release.dependencies) metadataMismatch(label, "归档清单与版本文档的依赖不一致");
        if (readmes && release.readme) {
            const auto& description = *release.readme;
            auto readme = registry.readme(node.source, node.name, node.version, description.hash);
            if (readme.bytes.size() != description.bytes || hashOf(readme.bytes) != description.hash || !json::isUTF8(readme.bytes))
                metadataMismatch(label, "README 的编码、字节数或摘要与版本文档不一致");
            registry.verified(readme);
        }
        auto& root = paths.sources;
        bool hasSource = fs::exists(root) || linkLike(root);
        if (!hasSource || !expandedMatches(root, files, node.hash)) {
            if (hasSource && !repair) fail("LYK0011", label + " 的展开源码缓存损坏，请运行 lyra fetch：" + pathText(root));
            StagingDirectory scratch(root.parent_path());
            const auto& staged = scratch.path;
            fs::create_directory(staged / "src");
            for (const auto& [file, body] : files) {
                auto output = staged / fromUtf8(file);
                if constexpr (windows) {
                    if (fs::exists(output)) invalid(label + "：源码包路径在 Windows 上重名：" + file);
                    for (auto parent = output.parent_path(); parent != staged && fs::exists(parent); parent = parent.parent_path()) {
                        auto actual = fs::canonical(parent).filename();
                        if (actual != parent.filename()) invalid(label + "：源码包目录在 Windows 上重名：" + file);
                    }
                }
                writeFile(output, body);
            }
            writeFile(staged / sourceCacheMarker, node.hash + "\n" + hashOf(files.at(manifestFile)) + "\n");
            std::optional<FileLock> exclusive;
            if (hasSource) {
                lease.reset();
                exclusive.emplace(paths.lease, FileLockMode::Exclusive, true, false);
                if (!exclusive->acquired()) io(label + " 的展开源码正在使用，请稍后重试 lyra fetch");
                removeCachedTree(root);
            }
            try {
                makeReadOnly(staged);
                fs::rename(staged, root);
            } catch (...) { removeCachedTree(staged); throw; }
            exclusive.reset();
            if (!lease) lease = std::make_shared<FileLock>(paths.lease, FileLockMode::Shared);
        }
        if (!options.readOnly && (linkLike(paths.artifact) || !fs::is_regular_file(paths.artifact) ||
                fs::file_size(paths.artifact) != artifact.size() || hashOf(readFile(paths.artifact)) != node.hash)) {
            if (linkLike(paths.artifact) || fs::is_directory(paths.artifact)) removeCachedTree(paths.artifact);
            publishArtifact(paths.artifact, artifact);
        }
        if (!options.readOnly) fs::last_write_time(paths.writer, fs::file_time_type::clock::now());
        leases.push_back(std::move(lease));
        return {std::move(manifest), std::move(root), std::move(resources), std::move(generation), std::move(generationRecord)};
    }

    Request dependency(const string& ownerSource, const fs::path& directory, const Dependency& dependency, string_view alias = {}, bool requireManifest = true) {
        if (!dependency.path.empty()) {
            auto root = fs::weakly_canonical(directory / dependency.path);
            if (requireManifest && !fs::is_regular_file(root / manifestFile))
                fail("LYK0013", "本地依赖 " + dependency.name + " 缺少清单：" + pathText(root / manifestFile));
            return {localSource(root, workspace), dependency.name, dependency.range, root, string(alias)};
        }
        string source;
        if (dependency.registry == "self") {
            if (ownerSource.starts_with("path:")) invalid(pathText(directory) + "：本地包使用 self 时须通过注册中心消费；请指定本地中心或 HTTP(S) URL");
            source = ownerSource;
        } else source = normalizeRegistry(dependency.registry, directory);
        return {source, dependency.name, dependency.range, {}, string(alias)};
    }

    std::vector<Request> dependencies(const Node& node, bool requireManifest = true) {
        std::vector<Request> requests;
        if (const auto* local = std::get_if<LocalInput>(&node.input)) {
            for (const auto& [alias, dep] : local->manifest.dependencies) requests.push_back(dependency(node.source, local->root, dep, alias, requireManifest));
        } else for (const auto& dep : std::get<Release>(node.input).dependencies) {
            requests.push_back({dep.registry == "self" ? node.source : dep.registry, dep.name, dep.range, {}});
        }
        return requests;
    }
};

struct Need { Request request; Strings path, ids; std::vector<DependencyStep> chain{}; };
struct Conflict { string message; std::vector<DependencyStep> chain; string code = "LYK0002"; };
struct State {
    std::map<string, const Node*> chosen;
    std::map<string, Need> paths;
};
string joined(const Strings& path) {
    string result;
    for (const auto& step : path) { if (!result.empty()) result += " → "; result += step; }
    return result;
}
void expand(Store& store, const Node& node, const Need& parent, std::vector<Need>& pending) {
    auto requests = store.dependencies(node);
    auto requester = identity(node.source, node.name) + "@" + node.version;
    for (auto& request : std::views::reverse(requests)) {
        auto path = parent.path;
        path.push_back(request.name + " " + request.range);
        auto chain = parent.chain;
        chain.push_back({requester, request.alias, request.name, request.range, request.source, {}});
        pending.push_back({std::move(request), std::move(path), parent.ids, std::move(chain)});
    }
}

const Record* pinnedRecord(const std::vector<Record>& records, const Request& request, const LockedNode& lock, bool lockedMode = false) {
    auto found = std::ranges::find_if(records, [&](const Record& item) { return item.version.text == lock.version; });
    if (found == records.end()) return nullptr;
    if (found->hash != lock.hash)
        fail(lockedMode ? "LYK0003" : "digest_mismatch", request.name + "@" + lock.version + " 的发布摘要与锁不符");
    return &*found;
}

string bannedMessage(const Request& request, const Record& record) {
    return request.name + "@" + record.version.text + " 已封禁：" + record.banReason;
}

struct SearchBudget {
    using Clock = std::chrono::steady_clock;
    Clock::time_point deadline = Clock::now() + std::chrono::seconds(5);
    std::size_t attempts{};

    void check(const Need& need) const {
        checkAnalysisCancellation();
        if (attempts > 10000 || Clock::now() >= deadline)
            throw PackageError{"LYK0002", "依赖解析超出回溯预算：" + joined(need.path), {}, {}, need.chain,
                "收窄版本范围，或更新造成冲突的依赖"};
    }

    decltype(auto) load(auto&& reader) {
        auto started = Clock::now();
        decltype(auto) result = reader();
        deadline += Clock::now() - started;
        return result;
    }
};

std::variant<State, Conflict> solve(Store& store, State state, std::vector<Need> pending, SearchBudget& budget) {
    while (!pending.empty()) {
        auto need = std::move(pending.back());
        pending.pop_back();
        budget.check(need);
        auto& req = need.request;
        auto id = identity(req.source, req.name);
        auto range = rangeOf(req.range);
        if (std::ranges::find(need.ids, id) != need.ids.end())
            return Conflict{"包依赖环：" + joined(need.path), std::move(need.chain)};
        if (auto found = state.chosen.find(id); found != state.chosen.end()) {
            const auto& version = found->second->version;
            if (range.accepts(versionOf(version))) continue;
            const auto& original = state.paths.at(id);
            auto chain = original.chain;
            if (!need.chain.empty()) need.chain.back().selectedVersion = version;
            chain.insert(chain.end(), need.chain.begin(), need.chain.end());
            return Conflict{"没有共同版本：\n  " + joined(original.path) + "（已选 " + version + "）\n  " + joined(need.path), std::move(chain)};
        }
        const auto& locks = store.lock.packages;
        auto lock = locks.find(id);
        bool pinned = lock != locks.end();
        bool target = store.updateTarget && id == identity(store.updateTarget->source, store.updateTarget->name);
        bool keepPin = !store.options.update && !target;
        bool requirePin = store.options.locked || store.fixedVersions.contains(id);
        if (requirePin && !pinned)
            return Conflict{"锁中缺少依赖：" + joined(need.path), std::move(need.chain), "LYK0003"};
        need.ids.push_back(id);
        auto tryNode = [&](const Node& node) -> std::variant<State, Conflict> {
            ++budget.attempts;
            budget.check(need);
            auto known = need;
            if (!known.chain.empty()) known.chain.back().selectedVersion = node.version;
            if (node.name != req.name) fail("LYK0013", "本地依赖包名不符：需要 " + req.name + "，实际为 " + node.name);
            if (!range.accepts(versionOf(node.version)))
                return Conflict{"版本范围不满足：" + joined(need.path) + "，找到 " + node.version, std::move(known.chain), "LYK0013"};
            auto next = state;
            next.chosen.emplace(id, &node);
            next.paths.emplace(id, known);
            auto work = pending;
            expand(store, node, known, work);
            return solve(store, std::move(next), std::move(work), budget);
        };
        if (!req.path.empty()) return tryNode(budget.load([&]() -> const Node& { return store.local(req.path); }));
        auto versions = budget.load([&] {
            try { return store.records(req); }
            catch (RegistryError& error) {
                if (pinned && store.options.offline) error.message += "，锁定 " + req.name + "@" + lock->second.version + " sha256=" + lock->second.hash;
                throw;
            }
        });
        auto* previous = pinned ? pinnedRecord(versions, req, lock->second, store.options.locked) : nullptr;
        if (requirePin && !previous)
            return Conflict{"注册中心缺少锁定版本：" + joined(need.path) + "@" + lock->second.version, need.chain, "LYK0003"};
        if (previous && keepPin && range.accepts(previous->version)) {
            if (previous->status == ReleaseStatus::Banned) fail("LYK0016", bannedMessage(req, *previous));
            auto first = static_cast<std::size_t>(previous - versions.data());
            std::rotate(versions.begin(), versions.begin() + first, versions.begin() + first + 1);
        }
        Conflict conflict{"没有匹配的已发布版本：" + joined(need.path), need.chain};
        const Record* banned = nullptr;
        bool tried = false;
        for (const auto& record : versions) {
            auto samePin = pinned && record.version.text == lock->second.version;
            if (!range.accepts(record.version) || (requirePin && !samePin)) continue;
            if (record.status == ReleaseStatus::Banned) {
                if (!range.caret) fail("LYK0016", bannedMessage(req, record));
                if (!banned) banned = &record;
                continue;
            }
            if (record.status == ReleaseStatus::Yanked && (!samePin || !keepPin)) continue;
            if (target && !store.targetVersion.empty() && record.version.text != store.targetVersion) continue;
            tried = true;
            auto answer = tryNode(budget.load([&]() -> const Node& { return store.released(req, record); }));
            if (std::holds_alternative<State>(answer)) return answer;
            conflict = std::move(std::get<Conflict>(answer));
        }
        if (!tried && banned) return Conflict{bannedMessage(req, *banned) + "\n  " + joined(need.path), need.chain, "LYK0016"};
        return conflict;
    }
    return state;
}

LockGraph readLock(const json::Object& obj, const string& where) {
    if (obj.getInteger("format") != 3)
        fail("LYK0012", where + "：不支持的锁格式，请移开旧锁后运行 lyra lock");
    LockGraph result;
    try {
        for (const auto& item : arrayField(obj, "packages", where)) {
            const auto& entry = asObject(item, where);
            auto id = required(entry, "id", where);
            auto source = required(entry, "source", where);
            auto name = required(entry, "name", where); packageName(name);
            auto version = required(entry, "version", where); versionOf(version);
            bool local = source.starts_with("path:");
            auto hash = required(entry, local ? "manifestSha256" : "sha256", where); validateHash(hash);
            if (entry.size() != 6 || id != identity(source, name) ||
                (local ? source.size() <= 5 : !source.starts_with("registry:") &&
                    (!isNetworkRegistry(source) || normalizeRemoteRegistry(source) != source)))
                invalid(where + "：锁中的包身份或字段无效：" + id);
            auto dependencies = stringList(entry, "dependencies", where);
            std::ranges::sort(dependencies);
            if (std::ranges::adjacent_find(dependencies) != dependencies.end()) invalid(where + "：重复的依赖边：" + id);
            if (!result.packages.emplace(id, LockedNode{std::move(source), std::move(name), std::move(version),
                    std::move(hash), std::move(dependencies)}).second)
                invalid(where + "：重复的包：" + id);
        }
        for (const auto& item : arrayField(obj, "members", where)) {
            const auto& entry = asObject(item, where);
            auto path = required(entry, "path", where);
            auto id = required(entry, "id", where);
            auto node = result.packages.find(id);
            if (entry.size() != 2 || (path != "." && !safeRelative(path)) || node == result.packages.end() ||
                node->second.source != "path:" + path || !result.members.emplace(path, id).second)
                invalid(where + "：锁中的 workspace 成员无效：" + path);
        }
        for (const auto& [id, node] : result.packages)
            for (const auto& child : node.dependencies)
                if (!result.packages.contains(child)) invalid(where + "：锁中缺少依赖节点：" + child);
        if (obj.size() != 3 || result.members.empty()) invalid(where + "：锁字段或成员列表无效");
    } catch (const PackageError& error) { fail("LYK0003", error.message); }
    catch (const RegistryError& error) { fail("LYK0003", error.message); }
    return result;
}

json::Object lockDocument(const LockGraph& lock) {
    json::Array members, packages;
    for (const auto& [path, id] : lock.members) members.emplace_back(json::Object{{"path", path}, {"id", id}});
    for (const auto& [id, node] : lock.packages) {
        json::Array dependencies;
        for (const auto& target : node.dependencies) dependencies.emplace_back(target);
        packages.emplace_back(json::Object{{"id", id}, {"source", node.source}, {"name", node.name},
            {"version", node.version}, {node.source.starts_with("path:") ? "manifestSha256" : "sha256", node.hash},
            {"dependencies", std::move(dependencies)}});
    }
    return json::Object{{"format", 3}, {"members", std::move(members)}, {"packages", std::move(packages)}};
}

struct Layout { fs::path root, entry; std::vector<fs::path> members; };
std::optional<std::vector<fs::path>> membersOfObject(const json::Object& obj, const fs::path& root, const ManifestSites* sites = nullptr) {
    auto field = obj.get("workspace"); if (!field) return std::nullopt;
    auto where = pathText(root);
    const auto& ws = validateField(sites, {"workspace"}, [&]() -> const json::Object& { return asObject(*field, where); });
    auto declared = validateField(sites, {"workspace", "members"}, [&] { return stringList(ws, "members", where); });
    std::vector<fs::path> members;
    if (obj.get("name")) members.push_back(root);
    for (std::size_t index = 0; index < declared.size(); ++index) validateField(sites, {"workspace", "members", std::to_string(index)}, [&] {
        const auto& member = declared[index];
        if (!safeRelative(member)) invalid("workspace 成员须为内部目录：" + member);
        auto resolved = fs::weakly_canonical(root / fromUtf8(member));
        if (!safeRelative(pathText(resolved.lexically_relative(root)))) invalid("workspace 成员指向外部目录：" + member);
        if (std::find(members.begin(), members.end(), resolved) != members.end()) invalid("重复 workspace 成员：" + member);
        if (!fs::is_regular_file(resolved / manifestFile)) invalid("workspace 成员缺少清单：" + member);
        members.push_back(std::move(resolved));
    });
    if (members.empty()) validateField(sites, {"workspace", "members"}, [&] { invalid("workspace 至少需要一个包"); });
    std::ranges::sort(members, {}, [&](const fs::path& member) {
        return pathText(member.lexically_relative(root));
    });
    return members;
}

std::optional<std::vector<fs::path>> membersOf(const fs::path& root) {
    auto file = root / manifestFile;
    return membersOfObject(ManifestParser(readFile(file), pathText(file)).parse(), root);
}
Layout layout(const fs::path& directory) {
    auto dir = fs::canonical(directory);
    if (!fs::is_regular_file(dir / manifestFile)) invalid("找不到包清单：" + pathText(dir / manifestFile));
    for (auto candidate = dir; ; candidate = candidate.parent_path()) {
        if (fs::is_regular_file(candidate / manifestFile)) {
            auto members = membersOf(candidate);
            if (members && (candidate == dir || std::find(members->begin(), members->end(), dir) != members->end())) {
                auto entry = std::find(members->begin(), members->end(), dir) == members->end() ? fs::path{} : dir;
                return {candidate, entry, std::move(*members)};
            }
        }
        if (candidate == candidate.root_path()) break;
    }
    return {dir, dir, {dir}};
}

std::optional<string> readOptional(const fs::path& file) {
    if (!fs::exists(file)) return {};
    return readFile(file);
}

struct WorkspaceAccess {
    fs::path root, journal, guard;
    FileLock file;

    static fs::path guardPath(const fs::path& root) {
        auto folder = root / ".lyra";
        if (linkLike(folder)) io("工作区的 .lyra 目录不能是链接：" + pathText(folder));
        return folder / "dependencies.lock";
    }

    WorkspaceAccess(const fs::path& root, bool write, bool wait = true)
        : root(root), journal(root / ".lyra/dependency-transaction.json"), guard(guardPath(root)),
          file(guard, write ? FileLockMode::Exclusive : FileLockMode::Shared, write, wait) {
        if (!file.acquired() && fs::exists(guard))
            io("工作区依赖正在更新，请稍后重试：" + pathText(root));
        if (!fs::exists(journal)) return;
        if (!write) io("工作区有尚未完成的依赖写入，请运行 lyra lock 恢复：" + pathText(root));
        recover();
    }

    void commit(const fs::path& manifest, const string& before, const string& after,
                const std::optional<string>& oldLock, const string& newLock) {
        auto lock = root / "lyra.lock";
        auto member = pathText(manifest.parent_path().lexically_relative(root));
        json::Object record{{"member", member}, {"oldManifest", before}, {"newManifestSha256", hashOf(after)},
            {"oldLock", oldLock ? json::Value(*oldLock) : json::Value(nullptr)}, {"newLockSha256", hashOf(newLock)}};
        auto recovery = render(json::Value(std::move(record)));
        if (recovery.size() > maxBytes) io("依赖事务记录超过文件大小限制");
        replaceFile(journal, recovery);
        try {
            replaceFile(manifest, after);
            replaceFile(lock, newLock);
        } catch (...) {
            recover();
            throw;
        }
        fs::remove(journal);
    }

    void recover() {
        // The journal holds the old bytes and the expected new hashes so recovery never overwrites an unrelated edit.
        auto label = pathText(journal);
        auto record = objectFrom(readFile(journal), label);
        auto member = required(record, "member", label);
        auto memberRoot = fs::weakly_canonical(root / fromUtf8(member));
        if ((member != "." && !safeRelative(member)) || pathText(memberRoot.lexically_relative(root)) != member)
            io("依赖事务记录的成员路径无效：" + label);
        auto manifest = memberRoot / manifestFile;
        auto lock = root / "lyra.lock";
        auto oldManifest = required(record, "oldManifest", label);
        auto newManifest = required(record, "newManifestSha256", label);
        auto newLock = required(record, "newLockSha256", label);
        validateHash(newManifest);
        validateHash(newLock);
        auto lockField = record.get("oldLock");
        if (!lockField) io("依赖事务记录缺少旧锁：" + label);
        std::optional<string> oldLock;
        if (!lockField->getAsNull()) oldLock = required(record, "oldLock", label);
        auto currentManifest = readOptional(manifest);
        auto currentLock = readOptional(lock);
        auto manifestWritten = currentManifest && hashOf(*currentManifest) == newManifest;
        auto lockWritten = currentLock && hashOf(*currentLock) == newLock;
        if ((!manifestWritten && currentManifest != oldManifest) || (!lockWritten && currentLock != oldLock))
            io("依赖事务涉及的文件已被外部修改，请检查：" + label);
        if (!(manifestWritten && lockWritten)) {
            if (manifestWritten && currentManifest != oldManifest) replaceFile(manifest, oldManifest);
            if (lockWritten && currentLock != oldLock) {
                if (oldLock) replaceFile(lock, *oldLock);
                else fs::remove(lock);
            }
        }
        fs::remove(journal);
    }
};

fs::path packageDirectory(fs::path directory) {
    directory = fs::canonical(directory);
    for (;;) {
        if (fs::is_regular_file(directory / manifestFile)) return directory;
        if (directory == directory.root_path()) fail("LYK0013", "当前目录不在 Lyra 包或工作区内");
        directory = directory.parent_path();
    }
}

void selectMember(Layout& ws, string_view member) {
    if (member.empty()) return;
    auto path = fromUtf8(member);
    if (path.is_absolute()) fail("LYK0013", "--package 需要 workspace 相对路径");
    auto selected = fs::weakly_canonical(ws.root / path);
    if (std::ranges::find(ws.members, selected) == ws.members.end())
        fail("LYK0013", "workspace 中找不到成员：" + string(member));
    ws.entry = std::move(selected);
}

void visitGraph(const string& id, const std::map<string, std::set<string>>& edges, std::set<string>& done, Strings& visiting) {
    if (done.contains(id)) return;
    if (auto found = std::find(visiting.begin(), visiting.end(), id); found != visiting.end()) {
        Strings chain;
        for (auto iter = found; iter != visiting.end(); ++iter) chain.push_back(iter->substr(iter->rfind('|') + 1));
        chain.push_back(id.substr(id.rfind('|') + 1));
        fail("LYK0002", "包依赖环：" + joined(chain));
    }
    visiting.push_back(id);
    for (const auto& target : edges.at(id)) visitGraph(target, edges, done, visiting);
    visiting.pop_back(); done.insert(id);
}

}

LocalPackageLayout localEntryPackages(const fs::path& directory) {
    auto ws = layout(directory);
    LocalPackageLayout result{ws.root, {}};
    for (const auto& root : ws.members) if (ws.entry.empty() || ws.entry == root) {
        auto file = root / manifestFile;
        result.packages.push_back({root, manifestFrom(readFile(file), pathText(file)).name});
    }
    return result;
}

namespace {
PackageOptions resolutionOptions(PackageOptions options) {
    if (options.readOnly) options.offline = true;
    if (options.update && options.locked) throw Diagnostic{"LYC0001", "--update 与 --locked 不能并用"};
    return options;
}

struct Resolution {
    Layout ws;
    fs::path lockPath;
    Store store;
    std::unique_ptr<WorkspaceAccess> access;
    std::optional<string> originalLock;
    string workspaceManifest, entry;
    Strings members;
    std::vector<Diagnostic> warnings;
    std::map<string, const Node*> chosen;
    LockGraph graphLock;
    bool changedLock = false;

    Resolution(const fs::path& directory, PackageOptions options, string_view member = {})
        : ws(layout(directory)), lockPath(ws.root / "lyra.lock"), store(ws.root, resolutionOptions(options)) {
        access = std::make_unique<WorkspaceAccess>(ws.root, !options.locked && !options.readOnly, !options.readOnly);
        workspaceManifest = readFile(ws.root / manifestFile);
        auto currentLayout = layout(directory);
        if (currentLayout.root != ws.root) io("工作区根已变化，请重试：" + pathText(directory));
        ws = std::move(currentLayout);
        selectMember(ws, member);
    }

    void loadLock() {
        const auto& options = store.options;
        originalLock = readOptional(lockPath);
        if (!originalLock) {
            if (options.locked) fail("LYK0003", "锁定构建缺少 " + pathText(lockPath));
            return;
        }
        const auto label = pathText(lockPath);
        try { store.lock = readLock(objectFrom(*originalLock, label), label); }
        catch (PackageError& error) {
            if (error.code == "LYK0001") error.code = "LYK0003";
            throw;
        }
    }

    void resolve() {
        loadLock();
        resolveGraph();
    }

    std::variant<State, Conflict> selectVersions(const std::vector<Need>& pending, SearchBudget& budget) {
        if (!store.updateTarget || !store.updateTarget->path.empty()) return solve(store, {}, pending, budget);
        const auto& target = *store.updateTarget;
        const auto id = identity(target.source, target.name);
        const auto& versions = budget.load([&]() -> const auto& { return store.records(target); });
        Conflict conflict{"找不到满足依赖图的 active 版本：" + id, {}};
        bool tried = false;
        for (const auto& record : versions) {
            if (record.status != ReleaseStatus::Active) continue;
            ++budget.attempts;
            budget.check(pending.back());
            tried = true;
            store.targetVersion = record.version.text;
            auto result = solve(store, {}, pending, budget);
            if (auto state = std::get_if<State>(&result)) {
                if (state->chosen.contains(id)) return result;
            } else conflict = std::move(std::get<Conflict>(result));
        }
        if (!tried) return solve(store, {}, pending, budget);
        return conflict;
    }

    void resolveGraph() {
        const auto& options = store.options;
        std::vector<Need> pending;
        for (const auto& member : ws.members) {
            const auto& node = store.local(member);
            auto id = identity(node.source, node.name);
            graphLock.members.emplace(pathText(member.lexically_relative(ws.root)), id);
            members.push_back(id);
            pending.push_back({{node.source, node.name, node.version, member}, {node.name + " " + node.version}, {}});
            if (member == ws.entry) entry = id;
            if (options.locked) {
                auto previous = store.lock.packages.find(id);
                if (previous == store.lock.packages.end() || previous->second.hash != node.hash)
                    fail("LYK0003", "清单与锁文件不符：" + pathText(member / manifestFile));
            }
        }
        if (options.locked && graphLock.members != store.lock.members)
            fail("LYK0003", "workspace 成员与锁文件不符：" + pathText(lockPath));
        std::ranges::reverse(pending);
        SearchBudget budget;
        auto resolution = selectVersions(pending, budget);
        if (auto error = std::get_if<Conflict>(&resolution)) {
            auto code = options.locked && error->code != "LYK0016" ? "LYK0003" : error->code;
            throw PackageError{code, std::move(error->message), {}, {}, std::move(error->chain),
                options.locked ? "运行 lyra lock 更新依赖图" : "检查依赖声明的版本范围和来源"};
        }
        chosen = std::move(std::get<State>(resolution).chosen);

        std::map<string, std::set<string>> edges;
        for (const auto& [id, node] : chosen) {
            auto& targets = edges[id];
            for (const auto& req : store.dependencies(*node)) targets.insert(identity(req.source, req.name));
            graphLock.packages.emplace(id, LockedNode{node->source, node->name, node->version, node->hash,
                {targets.begin(), targets.end()}});
            if (const auto* release = std::get_if<Release>(&node->input); release && release->yanked)
                warnings.push_back({"LYK0002", "沿用已撤回的锁定版本：" + node->name + "@" + node->version});
            if (node->source.starts_with("path:") && fromUtf8(node->source.substr(5)).is_absolute())
                warnings.push_back({"LYK0013", "锁中的绝对路径依赖无法移植：" + id});
        }
        if (options.offline && std::ranges::any_of(chosen, [](const auto& item) { return isNetworkRegistry(item.second->source); }))
            warnings.push_back({"LYK0009", "离线使用上次缓存的版本状态，联网后可重新检查撤回和封禁"});
        std::set<string> done;
        Strings visiting;
        for (const auto& [id, targets] : edges) visitGraph(id, edges, done, visiting);
        changedLock = graphLock != store.lock;
        if (options.locked) {
            if (changedLock) fail("LYK0003", "清单与锁文件不符：" + pathText(lockPath));
            checkSnapshot();
        }
    }

    void checkSnapshot() const {
        if (readFile(ws.root / manifestFile) != workspaceManifest || (!access->file.acquired() && fs::exists(access->guard)))
            io("工作区在读取期间发生变化，请重试：" + pathText(ws.root));
        if (readOptional(lockPath) != originalLock) io("解析期间锁发生变化，请重试：" + pathText(lockPath));
        for (const auto& [file, bytes] : store.originalManifests)
            if (readFile(file) != bytes) io("解析期间清单发生变化，请重试：" + pathText(file));
    }

    void saveLock() {
        if (!changedLock || store.options.readOnly) return;
        checkSnapshot();
        replaceFile(lockPath, render(json::Value(lockDocument(graphLock))));
    }

    void saveManifestAndLock(const fs::path& manifest, const string& before, const string& after) {
        checkSnapshot();
        if (store.originalManifests.at(manifest) != before)
            io("解析期间清单发生变化，请重试：" + pathText(manifest));
        if (before == after && !changedLock) return;
        access->commit(manifest, before, after, originalLock, render(json::Value(lockDocument(graphLock))));
    }

    PackageGraph materialize(bool readmes, bool wholeGraph = false, bool repair = false) {
        PackageGraph graph{ws.root, entry, {}, warnings, {}, members};
        std::set<string> needed;
        if (!wholeGraph && !store.options.readOnly && !entry.empty()) {
            auto visit = [&](auto&& walk, const string& id) -> void {
                if (needed.insert(id).second) for (const auto& child : graphLock.packages.at(id).dependencies) walk(walk, child);
            };
            visit(visit, entry);
        }
        for (const auto& [id, node] : chosen) {
            if (!needed.empty() && !needed.contains(id)) continue;
            auto [manifest, root, resources, generation, record] = store.materialize(*node, readmes, repair);
            if (!manifest.generation.empty()) {
                if (!store.options.readOnly) graph.generationLocks.push_back(lockGeneration(root, false));
                generation = std::make_shared<const GenerationState>(GenerationState{std::move(manifest.generation), {}});
            }
            ResolvedPackage package{id, node->name, node->version, root, {}, manifest.library,
                std::move(manifest.macroInputs), {}, std::move(resources), std::move(generation), {std::move(manifest.configuration)},
                std::make_shared<const NativeDeclaration>(std::move(manifest.native)), std::move(record)};
            for (const auto& [alias, dep] : manifest.dependencies) {
                auto req = store.dependency(node->source, root, dep);
                package.dependencies.emplace(alias, identity(req.source, req.name));
            }
            for (const auto& script : manifest.scripts) {
                auto label = node->name + "@" + node->version + " (" + node->source + ") " + script.name;
                graph.warnings.push_back({"LYK0007", "已声明但不会执行脚本：" + label + "：" + script.command});
                for (const auto& output : script.outputs) if (!fs::is_regular_file(root / output)) graph.missingOutputs.push_back(label + "：缺少 " + output);
            }
            graph.packages.push_back(std::move(package));
        }
        graph.registryInputs.assign(store.inputs.begin(), store.inputs.end());
        graph.cacheLeases = std::move(store.leases);
        return graph;
    }
};
}

std::string PackageGraph::configurationKey() const {
    llvm::SHA256 digest;
    auto append = [&](std::string_view value) { digest.update(std::to_string(value.size()) + ':'); digest.update(value); };
    append(configuration.key());
    append(testPackage);
    for (const auto& package : packages) {
        append(package.id);
        append(configurationFor(package).key());
    }
    return llvm::toHex(digest.final(), true);
}

void configurePackages(PackageGraph& graph, const ConfigurationOptions& options, std::string_view testPackage) {
    graph.configuration = {options.target, options.release};
    graph.testPackage = testPackage;
    for (auto& package : graph.packages) package.configuration.overrides.clear();
    auto entry = std::string_view(graph.entry);
    if (entry.empty() && graph.members.size() == 1) entry = graph.members.front();
    for (const auto& input : options.overrides) {
        if (input.package.empty() && entry.empty())
            throw Diagnostic{"LYCFG0001", "工作区中的 cfg 覆写需要限定包名：" + input.key};
        ResolvedPackage* selected = nullptr;
        for (auto& package : graph.packages) {
            bool match = input.package.empty() ? package.id == entry : package.name == input.package;
            if (!match) continue;
            if (selected) throw Diagnostic{"LYCFG0001", "cfg 覆写的包名有歧义：" + input.package};
            selected = &package;
        }
        if (!selected) throw Diagnostic{"LYCFG0001", "找不到 cfg 覆写的包：" + input.package};
        auto& config = selected->configuration;
        auto value = configurationOverrideValue(config.options, input);
        if (!config.overrides.emplace(input.key, std::move(value)).second)
            throw Diagnostic{"LYCFG0001", "重复的 cfg 覆写：" + selected->name + ':' + input.key};
    }
}

ResourceExclusion packageResourceExclusion(const ResolvedPackage& package) {
    if (!package.generation) return {};
    return [generation = package.generation](std::string_view path) { return inactiveGeneratedPath(generation.get(), path); };
}

void selectPackageInputs(PackageGraph& graph, std::string_view entry, bool verify) {
    graph.generationErrors.clear();
    if (entry.empty()) entry = graph.entry;
    std::map<std::string_view, ResolvedPackage*> packages;
    for (auto& package : graph.packages) packages.emplace(package.id, &package);
    std::vector<std::string_view> pending;
    if (!entry.empty()) pending.push_back(entry);
    else for (const auto& id : graph.members) pending.push_back(id);
    std::set<std::string_view> visited;
    while (!pending.empty()) {
        checkAnalysisCancellation();
        auto id = pending.back();
        pending.pop_back();
        auto found = packages.find(id);
        if (found == packages.end() || !visited.insert(id).second) continue;
        auto& package = *found->second;
        for (const auto& [alias, dependency] : package.dependencies) pending.push_back(dependency);
        auto context = graph.configurationFor(package);
        if (package.generation) {
            auto generation = std::make_shared<GenerationState>(*package.generation);
            try {
                selectGeneration(*generation, package.root, context);
                if (verify && !generation->active->empty()) {
                    if (package.packedGenerationRecord)
                        generation->records = generationRecords(*package.packedGenerationRecord, package.name, generation.get());
                    else generation->records = loadGenerationRecords(package.root, generation.get());
                    verifyGeneration(*generation, package.root, package.resources.get());
                }
            } catch (Diagnostic& error) {
                error.message = package.name + "：" + error.message;
                if (error.code == "LYGEN0001" && !error.message.contains("lyra generate"))
                    error.message += "。运行 lyra generate 刷新";
                if (!error.site) error.site = sourceText(package.root / manifestFile, {}, {}).site({0, 0});
                graph.generationErrors.push_back(std::move(error));
            }
            package.generation = std::move(generation);
        }
        if (package.nativeDeclaration) {
            const auto& declared = *package.nativeDeclaration;
            auto& native = package.native;
            native = {};
            auto add = [&](const NativePackage& inputs) {
                auto append = [&](auto& to, const auto& from) {
                    for (const auto& path : from) if (!inactiveGeneratedPath(package.generation.get(), pathText(path)) &&
                        std::ranges::find(to, path) == to.end()) to.push_back(path);
                };
                append(native.sources, inputs.sources);
                append(native.headers, inputs.headers);
                append(native.includeDirs, inputs.includeDirs);
                for (const auto& [target, archives] : inputs.archives) {
                    if (!archives.empty() && std::ranges::all_of(archives, [&](const auto& path) {
                            return inactiveGeneratedPath(package.generation.get(), pathText(path)).has_value();
                        })) continue;
                    auto& files = native.archives[target];
                    append(files, archives);
                }
            };
            add(declared.common);
            for (const auto& clause : declared.when) {
                auto source = sourceText(package.root / manifestFile, clause.condition, {});
                if (evaluateConfiguration(parseConfigurationPredicate(source), source, context)) add(clause.inputs);
            }
        }
    }
}

PackageGraph resolvePackages(const fs::path& directory, PackageOptions options) {
    std::optional<Resolution> current;
    try {
        auto& resolution = current.emplace(directory, options);
        resolution.resolve();
        auto graph = resolution.materialize(false);
        resolution.saveLock();
        return graph;
    } catch (const RegistryError& error) {
        auto diagnostic = dependencyError(error);
        if (options.readOnly && current) {
            auto& paths = current->store.inputs;
            if (!error.resource.empty()) paths.insert(error.resource);
            diagnostic.registryInputs.assign(paths.begin(), paths.end());
            if (diagnostic.code == "LYK0009" && !diagnostic.message.contains("lyra fetch"))
                diagnostic.message += "，请运行 lyra fetch";
        }
        throw diagnostic;
    } catch (PackageError& error) {
        mapDependencyError(error);
        if (options.readOnly && current) error.registryInputs.assign(current->store.inputs.begin(), current->store.inputs.end());
        throw;
    } catch (const fs::filesystem_error& error) {
        io(error.what());
    }
}

PackageGraph indexPackages(const fs::path& directory) {
    try { return resolvePackages(directory, {.readOnly = true}); }
    catch (const PackageError&) {}
    auto workspace = directory;
    try { workspace = layout(directory).root; }
    catch (const PackageError&) {}
    PackageGraph graph{workspace, "$editor", {{"$editor", "", "", directory, {}, false}}, {}, {}, {}};
    std::optional<WorkspaceAccess> access;
    try { access.emplace(workspace, false, false); }
    catch (const PackageError&) { return graph; }
    Store store(workspace, {.offline = true, .readOnly = true});
    auto lock = workspace / "lyra.lock";
    if (fs::is_regular_file(lock)) {
        try { store.lock = readLock(objectFrom(readFile(lock), pathText(lock)), pathText(lock)); }
        catch (const PackageError&) {}
    }
    std::map<string, ResolvedPackage> packages;
    auto add = [&](auto&& visit, const Node& node) -> void {
        auto id = identity(node.source, node.name);
        if (packages.contains(id)) return;
        auto [manifest, root, resources, generation, record] = store.materialize(node, false);
        if (!manifest.generation.empty()) {
            generation = std::make_shared<const GenerationState>(GenerationState{std::move(manifest.generation), {}});
        }
        auto entry = packages.emplace(id, ResolvedPackage{id, node.name, node.version, root, {}, manifest.library,
            std::move(manifest.macroInputs), {}, std::move(resources), std::move(generation), {std::move(manifest.configuration)},
            std::make_shared<const NativeDeclaration>(std::move(manifest.native)), std::move(record)}).first;
        for (const auto& [alias, dependency] : manifest.dependencies) {
            auto& target = entry->second.dependencies[alias];
            try {
                auto request = store.dependency(node.source, root, dependency);
                const Node* child = nullptr;
                if (!request.path.empty()) child = &store.local(request.path);
                else {
                    auto locked = store.lock.packages.find(identity(request.source, request.name));
                    if (locked != store.lock.packages.end()) {
                        auto* record = pinnedRecord(store.records(request), request, locked->second);
                        if (record && record->status != ReleaseStatus::Banned) child = &store.released(request, *record);
                    }
                }
                if (child && child->name == request.name && rangeOf(request.range).accepts(versionOf(child->version))) {
                    visit(visit, *child);
                    target = identity(child->source, child->name);
                }
            } catch (const PackageError&) {}
            catch (const RegistryError& error) { if (!error.resource.empty()) store.inputs.insert(error.resource); }
            catch (const fs::filesystem_error&) {}
        }
    };
    if (!fs::is_regular_file(directory / manifestFile)) return graph;
    try {
        const auto& entry = store.local(directory);
        add(add, entry);
        graph.entry = identity(entry.source, entry.name);
        graph.packages.clear();
        for (auto& [id, package] : packages) graph.packages.push_back(std::move(package));
    } catch (const PackageError&) {}
    graph.registryInputs.assign(store.inputs.begin(), store.inputs.end());
    graph.cacheLeases = std::move(store.leases);
    return graph;
}

std::vector<fs::path> indexLocalPackageRoots(const fs::path& directory) {
    std::set<fs::path> seen;
    auto visit = [&](auto&& walk, const fs::path& root) -> void {
        if (!seen.insert(root).second || !fs::is_regular_file(root / manifestFile)) return;
        try {
            auto manifest = manifestFrom(readFile(root / manifestFile), pathText(root / manifestFile));
            for (const auto& [alias, dependency] : manifest.dependencies) if (!dependency.path.empty())
                walk(walk, fs::weakly_canonical(root / dependency.path));
        } catch (const PackageError&) {}
        catch (const fs::filesystem_error&) {}
    };
    try {
        for (const auto& member : layout(directory).members) visit(visit, member);
    } catch (const PackageError&) {}
    catch (const fs::filesystem_error&) {}
    visit(visit, directory);
    return {seen.begin(), seen.end()};
}

std::string readNativePackageFile(const fs::path& root, const fs::path& relative) {
    validateNativeFile(root, relative);
    return readFile(root / relative);
}

std::vector<ManifestCompletion> completeManifest(const Source& source, std::size_t offset) {
    ManifestCursor cursor{offset};
    auto where = pathText(source.path);
    try { ManifestParser(source.text, where, nullptr, &cursor).parse(); }
    catch (const ManifestCompleted&) {}
    catch (const PackageError&) {}
    return std::move(cursor.items);
}

std::optional<Diagnostic> validateManifest(const Source& source) {
    auto where = pathText(source.path);
    ManifestSites sites;
    try {
        auto object = ManifestParser(source.text, where, &sites).parse();
        if (object.get("name") || !object.get("workspace")) manifestFromObject(object, where, &sites);
        if (object.get("workspace")) membersOfObject(object, fs::weakly_canonical(source.path.parent_path()), &sites);
    } catch (const PackageError& error) {
        return at(source, error.span.value_or(Span{0, 0}), error.code, error.message);
    } catch (const fs::filesystem_error& error) {
        return at(source, {0, 0}, "LYK0006", error.what());
    }
    return {};
}

namespace {
void newPackage(const fs::path& directory, string name, bool library) {
    auto root = fs::absolute(directory).lexically_normal();
    if (!root.has_filename() && root.has_relative_path()) root = root.parent_path();
    if (name.empty()) name = "local/" + pathText(root.filename());
    packageName(name);
    if (fs::exists(root)) invalid("目标目录已存在：" + pathText(root));
    StagingDirectory scratch(root.parent_path()); auto stage = scratch.path / "new";
    writeFile(stage / manifestFile, render(json::Object{{"name", name}, {"version", "0.1.0"}, {"kind", library ? "lib" : "app"}, {"dependencies", json::Object{}}}));
    string source = "pub fn answer(): Int { 42 }\n";
    if (!library) source += "\nfn main(): Unit { print(answer()) }\n";
    writeFile(stage / "src" / (library ? "lib.ly" : "main.ly"), source);
    writeFile(stage / "tests" / "answer.ly", "import self.{answer}\n\n"
              "fn main(): Unit {\n    #assert(answer() == 42, \"expected 42\")\n}\n");
    fs::rename(stage, root);
    std::cout << pathText(root) << '\n';
}

struct PublishLock {
    fs::path path;
    explicit PublishLock(const fs::path& registry) : path(registry / ".publish-lock") {
        fs::create_directories(registry);
        if (!fs::create_directory(path)) io("注册中心正在发布或有未清理的 .publish-lock：" + pathText(registry));
    }
    ~PublishLock() { std::error_code error; fs::remove(path, error); }
};

struct Publication {
    fs::path root;
    string name, version, kind, archive, hash;
    std::set<PublishedDependency> dependencies;
};

Publication preparePublication(const fs::path& directory) {
    auto root = fs::canonical(directory);
    auto declared = readFile(root / manifestFile);
    auto manifest = manifestFrom(declared, pathText(root / manifestFile));
    auto generationLock = manifest.generation.empty() ? nullptr : lockGeneration(root, false);
    auto files = collect(root);
    if (files.at(manifestFile) != declared) io("打包期间包清单发生变化：" + pathText(root / manifestFile));
    auto dependencies = publishedDependencies(manifest);
    auto resources = collectResources(root, files, manifest.configuration);
    auto materialized = nativeFilePaths(manifest.native);
    for (const auto& [macro, inputs] : manifest.macroInputs)
        for (const auto& [name, path] : inputs) materialized.insert(path);
    if (!manifest.generation.empty()) {
        auto path = root / generationRecordFile;
        if (fs::is_symlink(fs::symlink_status(path))) invalid("生成来源记录不能是符号链接：" + pathText(path));
        auto record = fs::is_regular_file(path) ? readFile(path) : string{};
        auto produced = verifyGeneration({manifest.generation, generationRecords(record, pathText(path))}, root, nullptr, true);
        for (const auto& [name, bytes] : produced) {
            auto disk = files.find(name);
            if (disk != files.end() && (!bytes || disk->second != *bytes)) io("打包期间生成文件发生变化：" + name);
            auto [found, inserted] = resources.try_emplace(name, bytes);
            if (!inserted && (bool(found->second) != bool(bytes) || (bytes && *found->second != *bytes)))
                io("打包期间生成文件发生变化：" + name);
        }
        for (const auto& [task, definition] : manifest.generation)
            for (const auto& input : definition.inputs) if (definition.publishInputs.contains(input.path))
                for (const auto& [name, bytes] : produced) if (bytes && generationOutputContains(input, name)) {
                    if (!safeRelative(name)) invalid("发布的生成输入需要可移植的文件名：" + name);
                    files.try_emplace(name, *bytes);
                    materialized.insert(fromUtf8(name));
                }
        std::erase_if(files, [&](const auto& entry) {
            const auto& name = entry.first;
            if (!name.starts_with("src/") || name.ends_with(".ly") || materialized.contains(fromUtf8(name))) return false;
            return std::ranges::any_of(manifest.generation, [&](const auto& task) {
                return std::ranges::any_of(task.second.inputs, [&](const auto& input) { return generationOutputContains(input, name); });
            });
        });
        files.emplace(generationRecordFile, std::move(record));
    }
    if (!resources.empty()) {
        for (const auto& [path, bytes] : resources)
            if (bytes && path.starts_with("src/") && !path.ends_with(".ly") && !materialized.contains(fromUtf8(path))) files.erase(path);
        files.emplace(embeddedEntry, archiveResources(resources));
    }
    auto archive = archiveOf(files);
    auto hash = hashOf(archive);
    return {std::move(root), std::move(manifest.name), std::move(manifest.version), manifest.library ? "lib" : "app",
        std::move(archive), std::move(hash), std::move(dependencies)};
}

string archiveName(const Publication& package) {
    return split(package.name, '/').back() + "-" + package.version + ".lypkg";
}

json::Object localDiscovery() {
    return json::Object{{"schema", 1}, {"protocol", 1}, {"registry", json::Object{{"name", "Lyra local registry"}}},
        {"access", "public"}, {"auth", json::Object{{"scheme", "bearer"}}},
        {"read", json::Object{{"packages", "packages/"}, {"artifacts", "artifacts/"}}}, {"write", nullptr}, {"capabilities", json::Array{}},
        {"trust", json::Object{{"publisherSignatures", "optional"}}}, {"keys", json::Array{}},
        {"limits", json::Object{{"artifactBytes", maxBytes}, {"readmeBytes", 1024 * 1024}, {"searchLimit", 100}}}};
}

json::Object versionDocument(const Publication& package, const string& publishedAt) {
    json::Array dependencies;
    for (const auto& dep : package.dependencies)
        dependencies.emplace_back(json::Object{{"name", dep.name}, {"range", dep.range}, {"registry", dep.registry}});
    return json::Object{{"schema", 1}, {"name", package.name}, {"version", package.version}, {"kind", package.kind}, {"sha256", package.hash},
        {"dependencies", std::move(dependencies)}, {"publishedAt", publishedAt}};
}

void reportPublished(const Publication& package) {
    std::cout << package.name << '@' << package.version << " sha256=" << package.hash << '\n';
}

void packPackage(const fs::path& directory, const fs::path& output, const string& registry) {
    auto package = preparePublication(directory);
    if (registry.empty()) {
        auto target = fs::absolute(output.empty() ? package.root / "dist" / archiveName(package) : output);
        if (fs::exists(target) && (!fs::is_regular_file(target) || readFile(target) != package.archive)) invalid("拒绝覆盖已有且内容不同的文件：" + pathText(target));
        if (!fs::exists(target)) replaceFile(target, package.archive);
        std::cout << pathText(target) << " sha256=" << package.hash << '\n';
        return;
    }
    auto source = normalizeRegistry(registry, fs::current_path());
    if (isNetworkRegistry(source)) invalid("pack --registry 需要本地目录，远程中心请使用 lyra publish");
    auto center = localRegistryDirectory(source);
    PublishLock guard(center);
    RegistryClient client(true, true);
    auto discoveryFile = client.discoveryPath(source);
    if (!fs::exists(discoveryFile)) replaceFile(discoveryFile, render(localDiscovery()));
    const auto& discovery = client.discover(source);
    if (discovery.signaturesRequired) fail("signature_required", "此本地中心要求发布者签名");
    if (package.archive.size() > discovery.artifactBytes) fail("payload_too_large", "源码包超过中心限制");

    auto packages = center / fromUtf8(discovery.packages);
    auto summary = packages / fromUtf8(package.name + ".json");
    auto version = packages / fromUtf8(package.name) / fromUtf8(package.version + ".json");
    auto artifact = center / fromUtf8(discovery.artifacts) / fromUtf8(package.hash + ".lypkg");
    auto now = timestampNow();
    json::Object index{{"schema", 1}, {"name", package.name}, {"updatedAt", now}, {"versions", json::Array{}}};
    if (fs::exists(summary)) index = objectFrom(readFile(summary), pathText(summary));
    auto records = recordsFrom(index, pathText(summary), package.name);
    auto existing = std::ranges::find_if(records, [&](const Record& item) { return item.version.text == package.version; });
    auto conflict = [&] { fail("version_exists", "不能覆盖已发布版本：" + package.name + "@" + package.version); };
    if (existing != records.end() && existing->hash != package.hash) conflict();
    bool hasVersion = fs::exists(version);
    if (hasVersion) {
        auto old = objectFrom(readFile(version), pathText(version));
        auto publishedAt = required(old, "publishedAt", pathText(version));
        validateTimestamp(publishedAt, pathText(version));
        if (old != versionDocument(package, publishedAt)) conflict();
        now = std::move(publishedAt);
    }
    if (fs::exists(artifact)) {
        if (hashOf(readFile(artifact)) != package.hash) fail("digest_mismatch", "注册中心现有制品 SHA-256 不匹配：" + pathText(artifact));
    } else if (existing != records.end()) io("注册中心缺少已发布制品：" + pathText(artifact));
    else replaceFile(artifact, package.archive);
    if (existing == records.end()) {
        if (!hasVersion) replaceFile(version, render(versionDocument(package, now)));
        auto& versions = *index.getArray("versions");
        versions.emplace_back(json::Object{{"version", package.version}, {"sha256", package.hash}, {"status", "active"}, {"publishedAt", now}});
        std::ranges::sort(versions, [](const Version& left, const Version& right) {
            return left.compare(right) < 0;
        }, [&](const json::Value& item) { return versionOf(required(*item.getAsObject(), "version", pathText(summary))); });
        index["updatedAt"] = std::max(now, required(index, "updatedAt", pathText(summary)));
        replaceFile(summary, render(std::move(index)));
    } else if (!hasVersion) io("注册中心缺少已发布版本文档：" + pathText(version));
    reportPublished(package);
}

void publishPackage(RegistryClient& client, const string& source, const fs::path& directory, const fs::path& metadataPath, const fs::path& readmePath) {
    auto package = preparePublication(directory);
    const auto& discovery = client.discover(source);
    if (package.archive.size() > discovery.artifactBytes) fail("payload_too_large", "源码包超过中心限制");
    json::Object metadata;
    string metadataBytes, readmeBytes;
    std::vector<RegistryPart> parts{{"artifact", "application/vnd.lyra.source-package", package.archive, archiveName(package)}};
    if (!metadataPath.empty()) {
        auto label = pathText(metadataPath);
        metadata = objectFrom(readFile(metadataPath), label);
        constexpr std::array keys{"description", "license", "keywords", "repository", "homepage", "signatures"};
        for (const auto& [key, value] : metadata) if (std::ranges::find(keys, key.str()) == keys.end())
            fail("invalid_metadata", label + "：未知展示字段 " + key.str());
        validateDisplay(metadata, label);
    }
    verifySignatures(metadata, package.name, package.version, package.hash, discovery.signaturesRequired);
    if (!metadataPath.empty()) {
        metadataBytes = render(std::move(metadata));
        parts.push_back({"metadata", "application/json", metadataBytes, {}});
    }
    if (!readmePath.empty()) {
        if (fs::file_size(readmePath) > discovery.readmeBytes) fail("readme_too_large", "README 超过中心限制");
        readmeBytes = readFile(readmePath);
        if (readmeBytes.size() > discovery.readmeBytes) fail("readme_too_large", "README 超过中心限制");
        if (!json::isUTF8(readmeBytes)) fail("invalid_metadata", "README 须为 UTF-8 文本");
        parts.push_back({"readme", "text/markdown; charset=utf-8", readmeBytes, "readme.md"});
    }
    auto path = "/packages/" + package.name + "/versions/" + package.version;
    auto result = objectFrom(client.apiRequest(source, "publish", "PUT", path, {}, parts), "发布响应");
    if (required(result, "name", "发布响应") != package.name || required(result, "version", "发布响应") != package.version ||
        required(result, "sha256", "发布响应") != package.hash) metadataMismatch(package.name, "发布响应与上传的归档不一致");
    reportPublished(package);
}

string queryEscape(string_view value) {
    constexpr string_view hex = "0123456789ABCDEF";
    string escaped;
    for (unsigned char ch : value) {
        if (word(ch) || string_view("-._~").contains(ch)) escaped.push_back(static_cast<char>(ch));
        else { escaped.push_back('%'); escaped.push_back(hex[ch >> 4]); escaped.push_back(hex[ch & 15]); }
    }
    return escaped;
}

struct SearchOptions {
    string limit, cursor, sort;
    std::map<string_view, Strings> filters;
};

void searchRegistry(RegistryClient& client, const string& source, string_view query, const SearchOptions& options) {
    if (!json::isUTF8(query) || characters(query) > 200) invalid("搜索查询最多 200 个 UTF-8 字符");
    string_view sort = options.sort.empty() ? "relevance" : string_view(options.sort);
    if (std::ranges::find(registrySearchSorts, sort) == registrySearchSorts.end()) invalid("搜索排序须为 relevance、recent 或 name");
    const auto& discovery = client.discover(source);
    if (sort == "name" && !discovery.searchSorts.contains(sort)) fail("read_only", "注册中心未声明支持 --sort name：" + source);
    if (query.empty() && sort == "relevance") sort = "recent";
    auto maximum = discovery.searchLimit;
    auto count = std::min<std::size_t>(20, maximum);
    string_view limit = options.limit;
    if (!limit.empty()) {
        auto parsed = std::from_chars(limit.data(), limit.data() + limit.size(), count);
        if (parsed.ec != std::errc{} || parsed.ptr != limit.data() + limit.size() || count == 0 || count > maximum)
            invalid("搜索 --limit 须为 1 至 " + std::to_string(maximum));
    }
    auto path = "/search?q=" + queryEscape(query) + "&limit=" + std::to_string(count) + "&sort=" + string(sort);
    if (!options.cursor.empty()) path += "&cursor=" + queryEscape(options.cursor);
    for (const auto& [filter, values] : options.filters) {
        auto flag = "--" + string(filter);
        if (!discovery.searchFilters.contains(filter)) fail("read_only", "注册中心未声明支持 " + flag + "：" + source);
        auto parameter = "&" + string(filter) + "=";
        for (const auto& value : values) {
            if (!json::isUTF8(value)) invalid(flag + " 需要 UTF-8 字符串");
            path += parameter + queryEscape(value);
        }
    }
    auto results = objectFrom(client.apiRequest(source, "search", "GET", path, {}, {}, true), "搜索响应");
    const auto& items = arrayField(results, "items", "搜索响应");
    auto next = results.get("nextCursor");
    if (!next || (!next->getAsNull() && !next->getAsString()) || items.size() > count) fail("invalid_metadata", "无效的搜索分页响应");
    for (const auto& value : items) {
        const auto& item = asObject(value, "搜索响应");
        packageName(required(item, "name", "搜索响应"));
        const auto* latest = item.getObject("latest");
        if (!latest) fail("invalid_metadata", "搜索响应缺少 latest");
        versionOf(required(*latest, "version", "搜索响应"));
        if (statusOf(*latest, "搜索响应") != ReleaseStatus::Active) fail("invalid_metadata", "搜索响应包含不可用版本");
        if (auto field = item.get("license")) {
            auto license = field->getAsString();
            if (!license || license->empty() || characters(*license) > 64)
                fail("invalid_metadata", "搜索响应的 license 须为 1 至 64 字符的 SPDX 表达式");
        }
    }
    std::cout << render(std::move(results));
}

void governRelease(RegistryClient& client, const string& source, string_view command, string_view identifier, const string& reason) {
    auto splitAt = identifier.find('@');
    string name(identifier.substr(0, splitAt));
    packageName(name);
    auto ownerAction = command == "yank" || command == "unyank";
    if (splitAt == string_view::npos && ownerAction) invalid("撤回需要形如 scope/name@version 的版本标识");
    auto path = "/packages/" + name;
    if (splitAt != string_view::npos) {
        auto version = versionOf(string(identifier.substr(splitAt + 1)));
        path += "/versions/" + version.text;
    }
    path += '/'; path += command;
    string body;
    if (command == "ban") {
        if (reason.empty() || !json::isUTF8(reason) || characters(reason) > 500) invalid("--reason 须提供 1 至 500 字符的封禁原因");
        body = render(json::Object{{"reason", reason}});
    }
    auto result = objectFrom(client.apiRequest(source, ownerAction ? "yank" : "ban", "POST", path, body), "治理响应");
    std::cout << render(std::move(result));
}

constexpr auto packageUsage = "lyra new <目录> [--name <包名>] [--lib]\n"
    "lyra lock <目录> [--locked|--update] [--offline]\n"
    "lyra fetch <目录> [--locked] [--offline]\n"
    "lyra pack <目录> [-o <源码包>|--registry <本地目录>]";
constexpr auto registryUsage = "lyra login|logout [<注册中心 URL>]\n"
    "lyra publish <目录> [--registry <URL>] [--metadata <JSON>] [--readme <Markdown>]\n"
    "lyra search [查询] [--registry <URL>] [--limit <条数>] [--cursor <游标>] [--sort <relevance|recent|name>]\n"
    "    [--keyword <关键词>]... [--license <SPDX>]... [--publisher <handle>]...";
constexpr auto governanceUsage = "lyra registry yank|unyank <包名>@<版本> [--registry <URL>]\n"
    "lyra registry ban <包名>[@<版本>] --reason <原因> [--registry <URL>]\n"
    "lyra registry unban <包名>[@<版本>] [--registry <URL>]";
constexpr auto configUsage = "lyra config set registry <URL>\nlyra config get|unset registry";

string configuredSource() {
    if (auto source = defaultRegistry()) return std::move(*source);
    invalid("尚未设置默认注册中心。请运行 lyra config set registry <URL> 或在命令中指定 URL");
}

void configCommand(const std::vector<string_view>& args) {
    if (args.size() == 2 && args[1] == "--help") {
        std::cout << configUsage << '\n';
        return;
    }
    if (args.size() < 3 || args[2] != "registry") invalid(configUsage);
    if (args[1] == "set" && args.size() == 4) setDefaultRegistry(args[3]);
    else if (args[1] == "unset" && args.size() == 3) setDefaultRegistry(std::nullopt);
    else if (args[1] == "get" && args.size() == 3) std::cout << configuredSource() << '\n';
    else invalid(configUsage);
}

void registryCommand(std::span<const string_view> args) {
    auto usage = registryUsage;
    if (args.front() == "registry") {
        args = args.subspan(1);
        usage = governanceUsage;
        if (args.size() == 1 && args.front() == "--help") {
            std::cout << usage << '\n';
            return;
        }
        constexpr std::array actions{"yank", "unyank", "ban", "unban"};
        if (args.empty() || std::ranges::find(actions, args.front()) == actions.end()) invalid(usage);
    }
    auto command = args.front();
    RegistryClient client;
    if (command == "login" || command == "logout") {
        if (args.size() > 2 || (args.size() == 2 && args[1].starts_with('-'))) invalid(usage);
        auto source = args.size() == 2 ? normalizeRemoteRegistry(args[1]) : configuredSource();
        if (command == "login") {
            auto response = client.login(source, readRegistryToken());
            std::cout << "已登录 " << source;
            if (!response.empty()) {
                auto account = objectFrom(response, "登录响应");
                if (auto user = account.getObject("account")) std::cout << " (" << required(*user, "handle", "登录响应") << ')';
            }
            std::cout << '\n';
        } else {
            client.logout(source);
            std::cout << "已注销 " << source << '\n';
        }
        return;
    }
    string registry, subject, reason;
    SearchOptions search;
    fs::path metadata, readme;
    for (std::size_t index = 1; index < args.size(); ++index) {
        auto flag = args[index];
        auto value = [&] {
            if (++index == args.size() || args[index].empty() || args[index].starts_with("--")) invalid(usage);
            return string(args[index]);
        };
        if (flag == "--registry" && registry.empty()) registry = value();
        else if (command == "publish" && flag == "--metadata" && metadata.empty()) metadata = fromUtf8(value());
        else if (command == "publish" && flag == "--readme" && readme.empty()) readme = fromUtf8(value());
        else if (command == "ban" && flag == "--reason" && reason.empty()) reason = value();
        else if (command == "search" && flag == "--limit" && search.limit.empty()) search.limit = value();
        else if (command == "search" && flag == "--cursor" && search.cursor.empty()) search.cursor = value();
        else if (command == "search" && flag == "--sort") {
            auto sort = value();
            if (!search.sort.empty() && search.sort != sort) invalid("搜索 --sort 只能指定一种排序");
            search.sort = std::move(sort);
        } else if (command == "search" && flag.starts_with("--") &&
                   std::ranges::find(registrySearchFilters, flag.substr(2)) != registrySearchFilters.end()) {
            search.filters[flag.substr(2)].push_back(value());
        } else if (!flag.empty() && flag.front() != '-' && subject.empty()) subject = flag;
        else invalid(usage);
    }
    if (subject.empty() && command != "search") invalid(usage);
    auto source = registry.empty() ? configuredSource() : normalizeRemoteRegistry(registry);
    if (command == "publish") publishPackage(client, source, fromUtf8(subject), metadata, readme);
    else if (command == "search") searchRegistry(client, source, subject, search);
    else governRelease(client, source, command, subject, reason);
}

constexpr auto dependencyUsage =
    "lyra lock|fetch [目录] [--locked] [--offline]\n"
    "lyra lock [目录] --update\n"
    "lyra add <包名>|--path <目录> [--version <范围>|--exact] [--registry <URL>] [--as <简称>] [--no-fetch]\n"
    "lyra remove <简称或包名> [--offline]\n"
    "lyra update [简称或包名] [--no-fetch]\n"
    "lyra tree | why <简称或包名> | outdated [--all] [--exit-code] [--offline]\n"
    "使用 --package <成员路径> 选择 workspace 成员，--json 输出结构化数据";

struct DependencyArguments {
    string_view command, target, version, alias, registry, path, member;
    bool exact{}, noFetch{}, json{}, all{}, exitCode{};
    PackageOptions options;
};

[[noreturn]] void dependencyUsageError() { throw Diagnostic{"LYC0001", dependencyUsage}; }

DependencyArguments dependencyArguments(const std::vector<string_view>& args) {
    DependencyArguments result{};
    auto command = result.command = args.front();
    for (std::size_t index = 1; index < args.size(); ++index) {
        auto arg = args[index];
        auto value = [&] {
            if (++index == args.size() || args[index].empty() || args[index].starts_with('-')) dependencyUsageError();
            return args[index];
        };
        if (arg == "--json" && !result.json) result.json = true;
        else if (arg == "--package" && result.member.empty()) result.member = value();
        else if (arg == "--locked" && !result.options.locked && (command == "lock" || command == "fetch")) result.options.locked = true;
        else if (arg == "--offline" && !result.options.offline && command != "add" && command != "update") result.options.offline = true;
        else if (arg == "--all" && command == "outdated" && !result.all) result.all = true;
        else if (arg == "--exit-code" && command == "outdated" && !result.exitCode) result.exitCode = true;
        else if (arg == "--update" && !result.options.update && command == "lock") result.options.update = true;
        else if (arg == "--no-fetch" && !result.noFetch && (command == "add" || command == "update")) result.noFetch = true;
        else if (arg == "--exact" && !result.exact && command == "add") result.exact = true;
        else if (arg == "--version" && result.version.empty() && command == "add") result.version = value();
        else if (arg == "--as" && result.alias.empty() && command == "add") result.alias = value();
        else if (arg == "--registry" && result.registry.empty() && command == "add") result.registry = value();
        else if (arg == "--path" && result.path.empty() && command == "add") result.path = value();
        else if (!arg.empty() && !arg.starts_with('-') && result.target.empty()) result.target = arg;
        else dependencyUsageError();
    }
    if (command == "add" && (result.target.empty() == result.path.empty() ||
            (!result.path.empty() && !result.registry.empty()) || (result.exact && !result.version.empty()))) dependencyUsageError();
    if ((command == "remove" || command == "why") && result.target.empty()) dependencyUsageError();
    if ((command == "tree" || command == "outdated") && !result.target.empty()) dependencyUsageError();
    if (result.options.locked && result.options.update) dependencyUsageError();
    return result;
}

struct ManifestEdit {
    fs::path file;
    string bytes;
    ManifestSites sites;
    json::Object document;
    Manifest manifest;

    explicit ManifestEdit(const fs::path& root)
        : file(root / manifestFile), bytes(readFile(file)), document(ManifestParser(bytes, pathText(file), &sites).parse()),
          manifest(manifestFromObject(document, pathText(file), &sites)) {}

    json::Object& dependencies() {
        if (!document.get("dependencies")) document["dependencies"] = json::Object{};
        return *document.getObject("dependencies");
    }

    string rewritten() {
        auto content = render(json::Value(std::move(dependencies())));
        content.pop_back();
        if (auto found = sites.find({"dependencies"}); found != sites.end()) {
            auto span = found->second;
            return bytes.substr(0, span.begin) + content + bytes.substr(span.end);
        }
        auto close = bytes.rfind('}');
        auto lastValue = bytes.find_last_not_of(" \t\r\n", close - 1);
        return bytes.substr(0, lastValue + 1) + ",\n  \"dependencies\": " + content + "\n" + bytes.substr(close);
    }
};

string relativePathText(const fs::path& root, const fs::path& directory) {
    auto relative = root.lexically_relative(directory);
    return pathText(relative.empty() ? root : relative);
}

std::optional<string> matchDirect(const Manifest& manifest, string_view target) {
    if (auto alias = manifest.dependencies.find(string(target)); alias != manifest.dependencies.end()) return alias->first;
    Strings matches;
    for (const auto& [alias, dep] : manifest.dependencies) if (dep.name == target) matches.push_back(alias);
    if (matches.size() > 1) fail("LYK0008", "多个依赖简称匹配 " + string(target) + "：" + joined(matches) + "，请指定简称");
    if (matches.empty()) return {};
    return matches.front();
}

string dependencyKey(Store& store, const fs::path& root, const Dependency& dep) {
    auto request = store.dependency(localSource(root, store.workspace), root, dep);
    return identity(request.source, request.name);
}

string selectAlias(Store& store, const Manifest& manifest, const fs::path& root, const string& id, string_view name,
                   string_view requested, std::vector<Diagnostic>& warnings) {
    auto conflict = [&](const string& alias, const Dependency* existing) -> void {
        auto owner = existing ? dependencyKey(store, root, *existing) : "保留根名";
        fail("LYK0008", "依赖简称 " + alias + " 与 " + owner + " 冲突，候选 " + id + "，请指定 --as <简称>");
    };
    if (!requested.empty()) {
        string alias(requested);
        if (!dependencyAlias(alias)) conflict(alias, nullptr);
        auto existing = manifest.dependencies.find(alias);
        if (existing != manifest.dependencies.end() && dependencyKey(store, root, existing->second) != id)
            conflict(alias, &existing->second);
        return alias;
    }
    auto separator = name.find('/');
    string preferred(name.substr(separator + 1));
    std::ranges::replace(preferred, '-', '_');
    std::optional<string> previous;
    for (const auto& [alias, dep] : manifest.dependencies) {
        if (dependencyKey(store, root, dep) != id) continue;
        if (alias == preferred) return alias;
        if (!previous) previous = alias;
    }
    if (previous) return *previous;
    if (dependencyAlias(preferred) && !manifest.dependencies.contains(preferred)) return preferred;
    string fallback(name);
    std::ranges::replace(fallback, '/', '_');
    std::ranges::replace(fallback, '-', '_');
    auto existing = manifest.dependencies.find(fallback);
    if (existing != manifest.dependencies.end()) conflict(fallback, &existing->second);
    warnings.push_back({"LYK0008", "简称 " + preferred + " 已占用，使用 " + fallback});
    return fallback;
}

Request requestForAdd(Resolution& resolution, const DependencyArguments& args, Dependency& dep) {
    auto root = resolution.ws.entry;
    if (!args.path.empty()) {
        auto directory = fs::weakly_canonical(fs::absolute(fromUtf8(args.path)));
        auto file = directory / manifestFile;
        if (!fs::is_regular_file(file)) fail("LYK0013", "路径依赖缺少清单：" + pathText(file));
        auto manifest = manifestFrom(readFile(file), pathText(file));
        dep = {manifest.name, manifest.version, {}, fromUtf8(relativePathText(directory, root))};
        if (!args.exact) dep.range.insert(dep.range.begin(), '^');
    } else {
        string name(args.target);
        packageName(name);
        auto source = args.registry.empty() ? configuredSource() : normalizeRegistry(args.registry, fs::current_path());
        dep = {std::move(name), {}, isNetworkRegistry(source) ? source : relativePathText(localRegistryDirectory(source), root), {}};
        if (args.version.empty()) {
            auto& records = resolution.store.records({source, dep.name, {}, {}});
            auto newest = std::ranges::find_if(records, [](const Record& release) {
                return release.status == ReleaseStatus::Active && release.version.pre.empty();
            });
            if (newest == records.end()) {
                auto banned = std::ranges::find(records, ReleaseStatus::Banned, &Record::status);
                if (banned != records.end() && std::ranges::none_of(records, [](const auto& record) {
                        return record.status == ReleaseStatus::Active;
                    })) fail("LYK0016", bannedMessage({source, dep.name, {}, {}}, *banned));
                fail("LYK0002", dep.name + " 没有可用的正式版本，请用 --version 指定预发布版本");
            }
            dep.range = (args.exact ? "" : "^") + newest->version.text;
        }
    }
    if (!args.version.empty()) dep.range = args.version;
    rangeOf(dep.range);
    return resolution.store.dependency(localSource(root, resolution.ws.root), root, dep);
}

void configureTargetedUpdate(Resolution& resolution, string_view target) {
    auto& store = resolution.store;
    std::map<string, Request> directMatches, namedMatches;
    auto add = [](auto& matches, const Request& request) { matches.try_emplace(identity(request.source, request.name), request); };
    for (const auto& member : resolution.ws.members) {
        const auto& node = store.local(member);
        auto matchingMember = resolution.ws.entry.empty() || resolution.ws.entry == member;
        for (const auto& req : store.dependencies(node)) {
            auto id = identity(req.source, req.name);
            auto old = store.lock.packages.find(id);
            if (old != store.lock.packages.end() && rangeOf(req.range).accepts(versionOf(old->second.version)))
                store.fixedVersions.insert(id);
            if (!matchingMember) continue;
            if (req.alias == target) add(directMatches, req);
            if (req.name == target) add(namedMatches, req);
        }
    }
    if (directMatches.empty() && namedMatches.empty()) for (const auto& [id, pkg] : store.lock.packages) {
        if (pkg.name != target || pkg.source.starts_with("path:")) continue;
        add(namedMatches, Request{pkg.source, pkg.name, pkg.version, {}});
    }
    auto& matches = directMatches.empty() ? namedMatches : directMatches;
    if (matches.empty()) fail("LYK0002", "依赖图中找不到目标：" + string(target));
    if (matches.size() != 1) {
        Strings candidates;
        for (const auto& [id, req] : matches) candidates.push_back(id + (req.alias.empty() ? "" : "（" + req.alias + "）"));
        fail("LYK0008", "目标匹配多个依赖：" + joined(candidates) + "，请选择成员或依赖简称");
    }
    store.updateTarget = matches.begin()->second;
    store.fixedVersions.erase(matches.begin()->first);
    for (const auto& member : resolution.ws.members) for (const auto& req : store.dependencies(store.local(member))) {
        auto id = identity(req.source, req.name);
        if (store.fixedVersions.contains(id) && !rangeOf(req.range).accepts(versionOf(store.lock.packages.at(id).version)))
            store.fixedVersions.erase(id);
    }
}

void reportLock(const Resolution& resolution, bool jsonOutput) {
    if (jsonOutput) std::cout << render(json::Value(json::Object{{"path", pathText(resolution.lockPath)},
        {"packages", resolution.chosen.size()}}));
    else std::cout << pathText(resolution.lockPath) << " (" << resolution.chosen.size() << ")\n";
}

void fetchAfterCommit(Resolution& resolution) {
    auto retry = [](PackageError error) -> void {
        error.suggestion = "依赖变更已写入，请运行 lyra fetch 继续下载";
        throw error;
    };
    try { resolution.materialize(false, true, true); }
    catch (const RegistryError& error) { retry(dependencyError(error)); }
    catch (const PackageError& error) { retry(error); }
    catch (const fs::filesystem_error& error) { retry({"LYK0006", error.what()}); }
}

struct ExplainedEdge { string target, alias, range; };

json::Value nullableString(const string& value) {
    return value.empty() ? json::Value(nullptr) : json::Value(value);
}

struct DependencyQuery {
    Resolution resolution;
    std::map<string, string> members;
    std::set<string> reachable;
    std::map<string, std::vector<ExplainedEdge>> edges;

    explicit DependencyQuery(const DependencyArguments& args)
        : resolution(packageDirectory(fs::current_path()), {.locked = true, .readOnly = true}, args.member) {
        resolution.loadLock();
        const auto& lock = resolution.store.lock;
        for (const auto& [member, id] : lock.members)
            if (args.member.empty() || resolution.ws.root / fromUtf8(member) == resolution.ws.entry ||
                (member == "." && resolution.ws.root == resolution.ws.entry)) members.emplace(member, id);
        if (members.empty()) fail("LYK0003", "锁中缺少选定成员，请运行 lyra lock");
        std::map<string, std::set<string>> lockedEdges;
        for (const auto& [id, node] : lock.packages) lockedEdges.emplace(id, std::set<string>{node.dependencies.begin(), node.dependencies.end()});
        std::set<string> visited;
        Strings visiting;
        for (const auto& [id, node] : lock.packages) visitGraph(id, lockedEdges, visited, visiting);
        auto visit = [&](auto&& walk, const string& id) -> void {
            if (!reachable.insert(id).second) return;
            for (const auto& child : lock.packages.at(id).dependencies) walk(walk, child);
        };
        for (const auto& [member, id] : members) visit(visit, id);
    }

    const auto& packages() const { return resolution.store.lock.packages; }

    std::vector<Request> declarations(const LockedNode& package, Store* online) {
        auto& store = resolution.store;
        if (package.source.starts_with("path:")) {
            auto root = store.workspace / fromUtf8(package.source.substr(5));
            if (fs::is_regular_file(root / manifestFile)) return store.dependencies(store.local(root), false);
            return {};
        }
        Request request{package.source, package.name, package.version, {}};
        auto tryRead = [&](Store& source) -> std::vector<Request> {
            auto* record = pinnedRecord(source.records(request), request, package);
            if (!record) return {};
            const auto& node = source.released(request, *record);
            if (source.options.readOnly && record->status != ReleaseStatus::Banned) {
                try {
                    auto input = source.materialize(node, false);
                    std::vector<Request> dependencies;
                    for (const auto& [alias, dep] : input.manifest.dependencies)
                        dependencies.push_back(source.dependency(node.source, input.root, dep, alias));
                    return dependencies;
                } catch (const RegistryError& error) {
                    if (error.code != "offline_missing") throw;
                }
            }
            return source.dependencies(node);
        };
        try { return tryRead(store); }
        catch (const RegistryError& error) {
            if (error.code != "offline_missing" && error.code != "authentication_required") throw;
            if (online) return tryRead(*online);
            return {};
        }
    }

    void explain(Store* online = nullptr, bool allPackages = false) {
        for (const auto& [id, package] : packages()) {
            if (!allPackages && !reachable.contains(id)) continue;
            auto& explained = edges[id];
            if (package.dependencies.empty()) continue;
            std::map<string, std::vector<ExplainedEdge>> byTarget;
            for (const auto& request : declarations(package, online)) {
                auto target = identity(request.source, request.name);
                byTarget[target].push_back({target, request.alias, request.range});
            }
            for (const auto& target : package.dependencies) {
                auto known = byTarget.find(target);
                if (known == byTarget.end()) explained.push_back({target, {}, {}});
                else explained.insert(explained.end(), known->second.begin(), known->second.end());
            }
            std::ranges::sort(explained, [](const auto& left, const auto& right) {
                return std::tie(left.target, left.alias, left.range) < std::tie(right.target, right.alias, right.range);
            });
        }
        resolution.checkSnapshot();
    }
};

json::Object queryPackage(const string& id, const LockedNode& package) {
    return json::Object{{"id", id}, {"name", package.name}, {"version", package.version}, {"source", package.source}};
}

json::Object queryEdge(const DependencyQuery& query, const string& owner, const ExplainedEdge& edge) {
    auto result = queryPackage(edge.target, query.packages().at(edge.target));
    result["requester"] = owner;
    result["alias"] = nullableString(edge.alias);
    result["range"] = nullableString(edge.range);
    return result;
}

string queryLabel(const LockedNode& package) { return package.name + '@' + package.version + " (" + package.source + ')'; }

int queryTree(DependencyQuery& query, bool jsonOutput) {
    query.explain();
    if (jsonOutput) {
        json::Array members, packages;
        for (const auto& [member, id] : query.members) members.emplace_back(json::Object{{"path", member}, {"id", id}});
        for (const auto& id : query.reachable) {
            auto package = queryPackage(id, query.packages().at(id));
            json::Array edges;
            for (const auto& edge : query.edges.at(id)) edges.emplace_back(queryEdge(query, id, edge));
            package["dependencies"] = std::move(edges);
            packages.emplace_back(std::move(package));
        }
        std::cout << render(json::Value(json::Object{{"members", std::move(members)}, {"packages", std::move(packages)}}));
        return 0;
    }
    auto print = [&](auto&& visit, const string& id, const string& prefix, std::set<string>& expanded) -> void {
        for (const auto& edge : query.edges.at(id)) {
            std::cout << prefix << (edge.alias.empty() ? "?" : edge.alias) << " -> " << queryLabel(query.packages().at(edge.target));
            if (!edge.range.empty()) std::cout << " [" << edge.range << ']';
            if (!expanded.insert(edge.target).second) { std::cout << " (已列出)\n"; continue; }
            std::cout << '\n';
            visit(visit, edge.target, prefix + "  ", expanded);
        }
    };
    for (const auto& [member, id] : query.members) {
        std::cout << member << "  " << queryLabel(query.packages().at(id)) << '\n';
        std::set<string> expanded{id};
        print(print, id, "  ", expanded);
    }
    return 0;
}

int queryWhy(DependencyQuery& query, string_view target, bool jsonOutput) {
    query.explain();
    std::set<string> targets;
    for (const auto& [member, id] : query.members)
        for (const auto& edge : query.edges.at(id)) if (edge.alias == target) targets.insert(edge.target);
    if (targets.empty()) for (const auto& id : query.reachable)
        if (id == target || query.packages().at(id).name == target) targets.insert(id);
    if (targets.empty()) fail("LYK0002", "依赖图中找不到：" + string(target));
    std::map<string, bool> reachesTarget;
    auto useful = [&](auto&& visit, const string& id) -> bool {
        if (auto found = reachesTarget.find(id); found != reachesTarget.end()) return found->second;
        auto match = targets.contains(id);
        for (const auto& edge : query.edges.at(id)) if (visit(visit, edge.target)) match = true;
        reachesTarget.emplace(id, match);
        return match;
    };
    json::Array chains;
    Strings display;
    std::size_t count = 0;
    std::vector<std::pair<string, ExplainedEdge>> path;
    auto explain = [&](auto&& visit, const string& member, const string& root, const string& id) -> void {
        if (!path.empty() && targets.contains(id)) {
            if (++count > 10000) fail("LYK0002", "依赖链超过 10000 条，请用 --package 缩小范围");
            if (jsonOutput) {
                json::Array steps;
                for (const auto& [requester, edge] : path) steps.emplace_back(queryEdge(query, requester, edge));
                chains.emplace_back(json::Object{{"path", member}, {"id", root}, {"steps", std::move(steps)}});
            } else {
                auto line = member + "  " + queryLabel(query.packages().at(root));
                for (const auto& [requester, edge] : path) {
                    line += " -> " + (edge.alias.empty() ? "?" : edge.alias);
                    if (!edge.range.empty()) line += '[' + edge.range + ']';
                    line += ' ' + queryLabel(query.packages().at(edge.target));
                }
                display.push_back(std::move(line));
            }
        }
        for (const auto& edge : query.edges.at(id)) if (reachesTarget.at(edge.target)) {
            path.emplace_back(id, edge);
            visit(visit, member, root, edge.target);
            path.pop_back();
        }
    };
    for (const auto& [member, id] : query.members) if (useful(useful, id)) explain(explain, member, id, id);
    if (!count) fail("LYK0002", "依赖图中找不到：" + string(target));
    if (jsonOutput) std::cout << render(json::Value(json::Object{{"target", string(target)}, {"chains", std::move(chains)}}));
    else for (const auto& line : display) std::cout << line << '\n';
    return 0;
}

struct OutdatedRow { string wanted, latest, status, hint{}; };

OutdatedRow availableVersions(Store& store, const LockedNode& locked, const std::vector<Range>& ranges) {
    auto accepted = [&](const Version& version) {
        return std::ranges::all_of(ranges, [&](const Range& range) { return range.accepts(version); });
    };
    if (locked.source.starts_with("path:")) {
        auto root = store.workspace / fromUtf8(locked.source.substr(5));
        if (!fs::is_regular_file(root / manifestFile)) return {{}, {}, "missing", "检查路径或重新运行 lyra add --path"};
        const auto& node = store.local(root);
        if (node.name != locked.name || !accepted(versionOf(node.version)))
            return {{}, node.version, "incompatible", "使用 lyra add --path 更新路径依赖声明"};
        return {node.version, node.version, "path"};
    }
    const auto& records = store.records({locked.source, locked.name, locked.version, {}});
    OutdatedRow row{{}, {}, "missing"};
    for (const auto& record : records) {
        if (record.version.text == locked.version) {
            switch (record.status) {
            case ReleaseStatus::Active: row.status = "active"; break;
            case ReleaseStatus::Yanked: row.status = "yanked"; break;
            case ReleaseStatus::Banned: row.status = "banned"; row.hint = record.banReason; break;
            }
        }
        if (record.status != ReleaseStatus::Active) continue;
        if (row.latest.empty()) row.latest = record.version.text;
        if (row.wanted.empty() && !ranges.empty() && accepted(record.version)) row.wanted = record.version.text;
    }
    return row;
}

int queryOutdated(DependencyQuery& query, const DependencyArguments& args, AnalysisDiagnostics& diagnostics) {
    auto offline = args.options.offline;
    Store store(query.resolution.ws.root, {.offline = offline});
    query.explain(&store, true);
    std::set<string> checked;
    if (args.all) {
        for (const auto& id : query.reachable) for (const auto& edge : query.edges.at(id)) checked.insert(edge.target);
    } else {
        for (const auto& [member, id] : query.members) for (const auto& edge : query.edges.at(id)) checked.insert(edge.target);
    }
    std::map<string, std::vector<Range>> ranges;
    for (const auto& [owner, edges] : query.edges) for (const auto& edge : edges)
        if (checked.contains(edge.target) && !edge.range.empty()) ranges[edge.target].push_back(rangeOf(edge.range));
    if (offline && std::ranges::any_of(checked, [&](const auto& id) { return isNetworkRegistry(query.packages().at(id).source); }))
        diagnostics.warnings.push_back({"LYK0009", "离线使用上次缓存的版本状态，联网后可重新检查撤回和封禁"});
    json::Array rows;
    bool outdated = false;
    for (const auto& id : checked) {
        const auto& package = query.packages().at(id);
        auto row = availableVersions(store, package, ranges[id]);
        auto higher = !row.latest.empty() && versionOf(row.latest).compare(versionOf(package.version)) > 0;
        outdated |= higher;
        if (args.json) {
            json::Object item{{"id", id}, {"name", package.name}, {"source", package.source}, {"current", package.version},
                {"wanted", nullableString(row.wanted)}, {"latest", nullableString(row.latest)}, {"status", row.status}, {"outdated", higher}};
            if (!row.hint.empty()) item["hint"] = row.hint;
            rows.emplace_back(std::move(item));
        } else {
            std::cout << id << "  current=" << package.version << "  wanted=" << (row.wanted.empty() ? "-" : row.wanted)
                      << "  latest=" << (row.latest.empty() ? "-" : row.latest) << "  " << row.status;
            if (!row.hint.empty()) std::cout << "  " << row.hint;
            std::cout << '\n';
        }
    }
    if (args.json) std::cout << render(json::Value(json::Object{{"packages", std::move(rows)}}));
    return args.exitCode && outdated ? 1 : 0;
}

int readDependencyCommand(const DependencyArguments& args, AnalysisDiagnostics& diagnostics) {
    DependencyQuery query(args);
    if (args.command == "tree") return queryTree(query, args.json);
    if (args.command == "why") return queryWhy(query, args.target, args.json);
    return queryOutdated(query, args, diagnostics);
}

int dependencyCommand(const std::vector<string_view>& words, AnalysisDiagnostics& diagnostics) {
    if (words.size() == 2 && words[1] == "--help") { std::cout << dependencyUsage << '\n'; return 0; }
    auto args = dependencyArguments(words);
    auto command = args.command;
    if (command == "tree" || command == "why" || command == "outdated") return readDependencyCommand(args, diagnostics);
    auto lockCommand = command == "lock" || command == "fetch";
    auto root = packageDirectory(lockCommand && !args.target.empty() ? fromUtf8(args.target) : fs::current_path());
    if (command == "update" && args.target.empty()) args.options.update = true;
    Resolution resolution(root, args.options, args.member);
    resolution.loadLock();
    if (command == "add" || command == "remove") {
        if (resolution.ws.entry.empty()) fail("LYK0013", "请用 --package 指定要修改的 workspace 成员");
        ManifestEdit edit(resolution.ws.entry);
        string alias, id, name, range;
        auto before = edit.bytes;
        if (command == "add") {
            Dependency dependency;
            auto request = requestForAdd(resolution, args, dependency);
            id = identity(request.source, request.name);
            name = request.name;
            range = dependency.range;
            alias = selectAlias(resolution.store, edit.manifest, resolution.ws.entry, id, name, args.alias, diagnostics.warnings);
            auto& declarations = edit.dependencies();
            if (!declarations.get(alias)) declarations[alias] = json::Object{};
            auto& item = *declarations.getObject(alias);
            item["name"] = name;
            item["version"] = range;
            if (dependency.path.empty()) {
                item.erase("path");
                item["registry"] = dependency.registry;
            } else {
                item.erase("registry");
                item["path"] = pathText(dependency.path);
            }
        } else {
            auto matched = matchDirect(edit.manifest, args.target);
            if (!matched) fail("LYK0002", "清单中找不到直接依赖：" + string(args.target));
            alias = *matched;
            name = edit.manifest.dependencies.at(alias).name;
            edit.dependencies().erase(alias);
        }
        auto after = edit.rewritten();
        resolution.store.replacements.emplace(edit.file, after);
        resolution.resolveGraph();
        resolution.saveManifestAndLock(edit.file, before, after);
        resolution.access.reset();
        if (command == "add" && !args.noFetch) fetchAfterCommit(resolution);
        if (command == "add") {
            const auto& installed = resolution.graphLock.packages.at(id);
            auto import = "import " + editorIdentifier(alias);
            if (args.json) std::cout << render(json::Value(json::Object{{"name", name}, {"alias", alias}, {"source", installed.source},
                {"version", installed.version}, {"range", range}, {"import", import}}));
            else std::cout << "added " << name << '@' << installed.version << " as " << alias << '\n' << import << '\n';
        } else if (args.json) std::cout << render(json::Value(json::Object{{"name", name}, {"alias", alias}}));
        else std::cout << "removed " << name << " (" << alias << ")\n";
    } else {
        if (command == "update" && !args.target.empty()) configureTargetedUpdate(resolution, args.target);
        resolution.resolveGraph();
        if (command == "fetch") {
            resolution.warnings = resolution.materialize(true, true, true).warnings;
            if (!args.json) for (const auto& [id, node] : resolution.chosen) if (const auto* release = std::get_if<Release>(&node->input))
                std::cout << node->name << '@' << node->version << (release->signatureVerified ? "：签名已验证\n" : "：未签名\n");
        }
        resolution.saveLock();
        resolution.access.reset();
        if (command == "update" && !args.noFetch) fetchAfterCommit(resolution);
        reportLock(resolution, args.json);
    }
    for (auto& warning : resolution.warnings) diagnostics.warnings.push_back(std::move(warning));
    return 0;
}

bool dependencyCommandName(string_view command) {
    constexpr std::array commands{"add", "remove", "update", "lock", "fetch", "tree", "why", "outdated"};
    return std::ranges::find(commands, command) != commands.end();
}

void localPackageCommand(const std::vector<string_view>& args) {
    auto command = args.front();
    string name, registry;
    bool library = false;
    fs::path directory, output;
    for (std::size_t index = 1; index < args.size(); ++index) {
        auto arg = args[index];
        auto value = [&] { if (index + 1 >= args.size() || args[index + 1].empty() || args[index + 1].starts_with('-')) invalid(packageUsage); return string(args[++index]); };
        if (command == "new" && arg == "--lib" && !library) library = true;
        else if (command == "new" && arg == "--name" && name.empty()) name = value();
        else if (command == "pack" && arg == "-o" && output.empty() && registry.empty()) output = fromUtf8(value());
        else if (command == "pack" && arg == "--registry" && output.empty() && registry.empty()) registry = value();
        else if (directory.empty() && !arg.empty() && arg.front() != '-') directory = fromUtf8(arg);
        else invalid(packageUsage);
    }
    if (directory.empty()) invalid(packageUsage);
    if (command == "new") newPackage(directory, std::move(name), library);
    else packPackage(directory, output, registry);
}

constexpr auto cacheUsage = "lyra cache path|verify [--json]\nlyra cache prune [--older-than <时长>] [--max-size <大小>] [--json]";

bool cacheDigest(string_view name) {
    return name.size() == 64 && std::ranges::all_of(name, [](char ch) {
        return digit(ch) || (ch >= 'a' && ch <= 'f');
    });
}

struct CacheContent {
    fs::path partition;
    string digest;

    ContentPaths paths() const {
        auto locks = partition / "locks";
        return {partition / "artifacts" / (digest + ".lypkg"), partition / "sources" / digest,
            locks / (digest + ".lease"), locks / (digest + ".write")};
    }
};

bool cacheDirectory(const fs::path& directory) { return !linkLike(directory) && fs::is_directory(directory); }

std::vector<fs::path> cachePartitions(const fs::path& root) {
    std::vector<fs::path> partitions;
    if (!cacheDirectory(root)) return partitions;
    partitions.push_back(root);
    auto restricted = root / "restricted";
    if (cacheDirectory(restricted)) for (const auto& entry : fs::directory_iterator(restricted))
        if (cacheDigest(pathText(entry.path().filename())) && cacheDirectory(entry.path())) partitions.push_back(entry.path());
    std::ranges::sort(partitions);
    return partitions;
}

std::vector<CacheContent> cacheContent(const std::vector<fs::path>& partitions) {
    std::vector<CacheContent> result;
    for (const auto& partition : partitions) {
        std::set<string> digests;
        if (auto artifacts = partition / "artifacts"; cacheDirectory(artifacts)) {
            for (const auto& entry : fs::directory_iterator(artifacts)) {
                auto digest = pathText(entry.path().stem());
                if (entry.path().extension() == ".lypkg" && cacheDigest(digest)) digests.insert(std::move(digest));
            }
        }
        if (auto sources = partition / "sources"; cacheDirectory(sources)) {
            for (const auto& entry : fs::directory_iterator(sources)) {
                auto digest = pathText(entry.path().filename());
                if (cacheDigest(digest)) digests.insert(std::move(digest));
            }
        }
        if (!digests.empty() && (linkLike(partition / "artifacts") || linkLike(partition / "sources") || linkLike(partition / "locks")))
            fail("LYK0011", "缓存目录不能包含链接：" + pathText(partition));
        for (const auto& digest : digests) result.push_back({partition, digest});
    }
    return result;
}

int cacheVerify(const fs::path& root, bool jsonOutput, AnalysisDiagnostics& diagnostics) {
    auto entries = cacheContent(cachePartitions(root));
    json::Array problems;
    for (const auto& entry : entries) {
        auto files = entry.paths();
        try {
            FileLock writer(files.writer, FileLockMode::Shared, false);
            FileLock lease(files.lease, FileLockMode::Shared, false);
            if (linkLike(files.artifact)) io("制品缓存不可为链接");
            if (!fs::exists(files.artifact) && !fs::exists(files.sources)) continue;
            auto artifact = readFile(files.artifact);
            if (hashOf(artifact) != entry.digest) io("制品摘要不匹配");
            auto source = unpack(artifact, entry.digest);
            source.erase(embeddedEntry);
            source.erase(generationRecordFile);
            if ((linkLike(files.sources) || fs::exists(files.sources)) && !expandedMatches(files.sources, source, entry.digest))
                io("展开源码或校验标记与制品不一致");
        } catch (const PackageError& error) {
            problems.emplace_back(json::Object{{"sha256", entry.digest}, {"path", pathText(files.artifact)}, {"message", error.message}});
            diagnostics.errors.push_back({"LYK0011", pathText(files.artifact) + "：" + error.message, {}, {}, {}, "运行 lyra fetch 修复依赖缓存"});
        } catch (const fs::filesystem_error& error) {
            problems.emplace_back(json::Object{{"sha256", entry.digest}, {"path", pathText(files.artifact)}, {"message", error.what()}});
            diagnostics.errors.push_back({"LYK0011", error.what()});
        }
    }
    auto status = problems.empty() ? 0 : 1;
    if (jsonOutput) std::cout << render(json::Value(json::Object{{"checked", entries.size()}, {"invalid", std::move(problems)}}));
    else std::cout << "已检查 " << entries.size() << " 个制品缓存条目\n";
    return status;
}

using CacheUnits = std::initializer_list<std::pair<string_view, std::uint64_t>>;

std::uint64_t cacheQuantity(string_view input, CacheUnits units) {
    std::uint64_t value{};
    auto end = input.data() + input.size();
    auto parsed = std::from_chars(input.data(), end, value);
    auto suffix = string_view(parsed.ptr, end);
    auto unit = std::ranges::find(units, suffix, &std::pair<string_view, std::uint64_t>::first);
    if (parsed.ec != std::errc{} || unit == units.end() || value > std::numeric_limits<std::uint64_t>::max() / unit->second)
        throw Diagnostic{"LYC0001", "无效的缓存清理参数：" + string(input)};
    return value * unit->second;
}

struct PruneOptions {
    std::optional<std::chrono::seconds> age;
    std::optional<std::uint64_t> bytes;
    bool json{};
};

std::uint64_t cacheSize(const fs::path& path) {
    if (linkLike(path) || !fs::exists(path)) return 0;
    if (fs::is_regular_file(path)) return fs::file_size(path);
    if (!cacheDirectory(path)) return 0;
    std::uint64_t size = 0;
    for (auto entry = fs::recursive_directory_iterator(path); entry != fs::recursive_directory_iterator(); ++entry) {
        if (linkLike(entry->path())) { entry.disable_recursion_pending(); continue; }
        if (entry->is_regular_file()) size += entry->file_size();
    }
    return size;
}

struct PruneItem {
    fs::path path, source, lease, writer;
    fs::file_time_type used;
    std::uint64_t bytes;
};

std::vector<PruneItem> pruneItems(const fs::path& root) {
    auto partitions = cachePartitions(root);
    std::vector<PruneItem> items;
    auto observed = [](const fs::path& path) {
        std::error_code error;
        auto time = fs::last_write_time(path, error);
        return error ? fs::file_time_type::min() : time;
    };
    for (const auto& entry : cacheContent(partitions)) {
        auto files = entry.paths();
        FileLock writer(files.writer, FileLockMode::Shared, false, false);
        if (!writer.acquired()) continue;
        auto used = observed(files.writer);
        items.push_back({files.artifact, files.sources, files.lease, files.writer, used, cacheSize(files.artifact) + cacheSize(files.sources)});
    }
    for (const auto& partition : partitions) {
        auto metadata = partition / "metadata";
        if (!cacheDirectory(metadata)) continue;
        for (auto entry = fs::recursive_directory_iterator(metadata); entry != fs::recursive_directory_iterator(); ++entry) {
            auto file = entry->path();
            if (linkLike(file)) { entry.disable_recursion_pending(); continue; }
            if (file.extension() != ".cache" || !cacheDigest(pathText(file.stem())) || !entry->is_regular_file()) continue;
            auto lock = file; lock += ".lock";
            FileLock read(lock, FileLockMode::Shared, false, false);
            if (read.acquired()) items.push_back({file, {}, {}, lock, observed(file), cacheSize(file)});
        }
    }
    std::ranges::sort(items, [](const auto& left, const auto& right) {
        return std::tie(left.used, left.path) < std::tie(right.used, right.path);
    });
    return items;
}

int cachePrune(const fs::path& root, const PruneOptions& options) {
    const auto now = fs::file_time_type::clock::now();
    auto items = pruneItems(root);
    std::uint64_t size = 0, freed = 0;
    for (const auto& item : items) size += item.bytes;
    json::Array removed;
    for (const auto& item : items) {
        if (item.used == fs::file_time_type::min()) continue;
        auto age = std::chrono::duration_cast<std::chrono::seconds>(now - item.used);
        if (age < std::chrono::hours(1)) continue;
        if ((!options.age || age < *options.age) && (!options.bytes || size <= *options.bytes)) continue;
        FileLock writer(item.writer, FileLockMode::Exclusive, false, false);
        if (!writer.acquired()) continue;
        std::optional<FileLock> lease;
        if (!item.lease.empty()) {
            lease.emplace(item.lease, FileLockMode::Exclusive, false, false);
            if (!lease->acquired()) continue;
        }
        std::error_code changed;
        if (fs::last_write_time(item.lease.empty() ? item.path : item.writer, changed) != item.used || changed) continue;
        if (!item.source.empty()) removeCachedTree(item.source);
        fs::remove(item.path);
        freed += item.bytes;
        size -= item.bytes;
        removed.emplace_back(pathText(item.path));
    }
    if (options.json) std::cout << render(json::Value(json::Object{{"removed", std::move(removed)}, {"freedBytes", freed}, {"remainingBytes", size}}));
    else std::cout << "已清理 " << removed.size() << " 个条目，释放 " << freed << " 字节\n";
    return 0;
}

int cacheCommand(const std::vector<string_view>& args, AnalysisDiagnostics& diagnostics) {
    if (args.size() == 2 && args[1] == "--help") { std::cout << cacheUsage << '\n'; return 0; }
    auto usage = [] { throw Diagnostic{"LYC0001", cacheUsage}; };
    if (args.size() < 2) { usage(); return 2; }
    auto verb = args[1];
    if (verb != "path" && verb != "verify" && verb != "prune") usage();
    PruneOptions options;
    for (std::size_t index = 2; index < args.size(); ++index) {
        auto option = args[index];
        if (option == "--json" && !options.json) options.json = true;
        else if (verb != "prune" || index + 1 == args.size()) usage();
        else if (option == "--older-than" && !options.age) {
            auto age = cacheQuantity(args[++index], {{"s", 1}, {"m", 60}, {"h", 3600}, {"d", 86400}, {"w", 604800}});
            if (age > static_cast<std::uint64_t>(std::chrono::seconds::max().count())) usage();
            options.age = std::chrono::seconds(age);
        } else if (option == "--max-size" && !options.bytes) {
            options.bytes = cacheQuantity(args[++index], {{"", 1}, {"B", 1}, {"KB", 1000}, {"MB", 1000000}, {"GB", 1000000000},
                {"KiB", 1024}, {"MiB", 1024ull * 1024}, {"GiB", 1024ull * 1024 * 1024}});
        } else usage();
    }
    auto root = dependencyCachePath();
    if (verb == "verify") return cacheVerify(root, options.json, diagnostics);
    if (verb == "prune") {
        if (!options.age && !options.bytes) options.age = std::chrono::hours(24 * 30);
        return cachePrune(root, options);
    }
    if (options.json) std::cout << render(json::Value(json::Object{{"path", pathText(root)}}));
    else std::cout << pathText(root) << '\n';
    return 0;
}

void generateCommand(const std::vector<string_view>& args) {
    constexpr auto usage = "lyra generate [任务] [--package <目录>] [--target <目标>] [--release] [--test] [--cfg <键=值>]... [--offline] [--plan | --allow <摘要>...]";
    GenerationOptions options;
    Configuration context;
    std::vector<ConfigurationOverride> overrides;
    bool explicitTarget = false;
    fs::path directory;
    for (auto it = args.begin() + 1; it != args.end(); ++it) {
        auto argument = *it;
        auto value = [&] {
            if (++it == args.end() || it->empty() || it->starts_with('-')) invalid(usage);
            return *it;
        };
        if (argument == "--help" && args.size() == 2) { std::cout << usage << '\n'; return; }
        if (argument == "--package" && directory.empty()) directory = fromUtf8(value());
        else if (argument == "--offline" && !options.offline) options.offline = true;
        else if (argument == "--plan" && !options.plan) options.plan = true;
        else if (argument == "--target" && !explicitTarget) { context.target = &configurationTarget(value()); explicitTarget = true; }
        else if (argument == "--release" && !context.release) context.release = true;
        else if (argument == "--test" && !context.test) context.test = true;
        else if (argument == "--cfg") overrides.push_back(parseConfigurationOverride(value()));
        else if (argument == "--allow") {
            auto digest = value();
            if (!generationDigest(digest)) invalid("--allow 需要 SHA-256 摘要");
            options.grants.emplace(digest);
        } else if (!argument.empty() && !argument.starts_with('-') && options.task.empty()) options.task = argument;
        else invalid(usage);
    }
    if (options.plan && !options.grants.empty()) invalid(usage);
    if (directory.empty()) {
        directory = fs::current_path();
        while (!fs::is_regular_file(directory / manifestFile)) {
            if (directory == directory.root_path()) invalid("找不到包清单 lyra.json，请使用 --package");
            directory = directory.parent_path();
        }
    }
    auto root = fs::canonical(directory);
    auto declared = readFile(root / manifestFile);
    auto manifest = manifestFrom(declared, pathText(root / manifestFile));
    ConfiguredPackage configuration{std::move(manifest.configuration)};
    for (const auto& input : overrides) {
        if (!input.package.empty() && input.package != manifest.name) invalid("生成任务只接受本包的 cfg 覆写：" + input.package);
        if (!configuration.overrides.emplace(input.key, configurationOverrideValue(configuration.options, input)).second)
            invalid("重复的 cfg 覆写：" + input.key);
    }
    context.package = &configuration;
    GenerationState generation{std::move(manifest.generation), {}};
    selectGeneration(generation, root, context);
    generate(root, manifest.name, manifest.version, declared, std::move(generation), options);
}

bool localCommand(string_view name) {
    return name == "new" || name == "pack";
}
}

bool isPackageCommand(string_view name) {
    constexpr std::array commands{"config", "login", "logout", "publish", "search", "registry", "generate"};
    return name == "cache" || dependencyCommandName(name) || localCommand(name) || std::ranges::find(commands, name) != commands.end();
}

int packageCommand(const std::vector<string_view>& args, AnalysisDiagnostics& diagnostics) {
    if (args.empty() || !isPackageCommand(args.front())) invalid(string(packageUsage) + '\n' + registryUsage + '\n' + governanceUsage + '\n' + configUsage);
    try {
        if (args.front() == "cache") return cacheCommand(args, diagnostics);
        if (dependencyCommandName(args.front())) return dependencyCommand(args, diagnostics);
        if (localCommand(args.front())) localPackageCommand(args);
        else if (args.front() == "config") configCommand(args);
        else if (args.front() == "generate") generateCommand(args);
        else registryCommand(args);
    } catch (const RegistryError& error) {
        if (args.front() == "cache" || dependencyCommandName(args.front())) throw dependencyError(error);
        throw PackageError{error.code, error.message, {}, {}, {}, {}, ProtocolDetail{error.code, error.httpStatus}};
    } catch (PackageError& error) {
        if (dependencyCommandName(args.front())) mapDependencyError(error);
        throw;
    } catch (const fs::filesystem_error& error) {
        if (args.front() == "cache" || dependencyCommandName(args.front())) io(error.what());
        throw;
    }
    return 0;
}

}
