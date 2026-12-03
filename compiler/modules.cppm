module;
#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>
#include <llvm/Support/SHA256.h>
#include "timing.hpp"

export module lyra.modules;
import lyra.check;
import lyra.configured_syntax;
import lyra.generation;
import lyra.generics;
import lyra.packages;
import lyra.macros;
import lyra.numbers;
import lyra.platform;
import lyra.resources;
import lyra.syntax;

export namespace lyra {
struct Compilation { std::vector<Source> sources; Module syntax; std::vector<std::filesystem::path> readOnlyInputs{}; std::vector<NameReference> references{}; bool incompleteDeclaration{}; std::vector<EmbedInput> embeddedInputs{}; bool expandedMacros{}; std::string configurationKey{}; std::vector<MacroReadInput> macroReads{}; bool inactiveTestEntry{}; };

enum class TestSuite { Tests, Benchmarks, Fuzz };
const char* testDirectory(TestSuite suite);
bool isTestEntry(const std::filesystem::path& root, const std::filesystem::path& path);
std::vector<std::filesystem::path> testEntries(const std::filesystem::path& root, TestSuite suite = TestSuite::Tests);
bool activeTestEntry(const std::filesystem::path& path, const Configuration& configuration);
struct ParsedFileSyntax { std::string text; RecoveredSyntax parsed; };
struct CachedAuthoredSyntax {
    std::string text;
    std::shared_ptr<const Module> syntax;
    std::optional<std::size_t> conversionFile;
    std::vector<ExpressionExpansion> calls;
    bool configurationSensitive{};
};
struct ParseStats { double parseMs{}; std::size_t parsedFiles{}, reusedFiles{}; };
struct ParseCache {
    std::map<std::string, ParsedFileSyntax> files;
    std::optional<std::map<std::filesystem::path, CachedAuthoredSyntax>> authored;
    std::optional<ParseStats> stats;
};
struct EditorProbeEnvironment;
struct ReferenceModule { std::string name, package, version; std::filesystem::path root; bool selected; };
struct ReferenceExport { std::string module, name; SourceAnchor origin; std::optional<SourceAnchor> alias{}; std::optional<MacroKind> macro{}; std::optional<Span> documentation{}; };
struct ReferenceCatalog { std::map<std::string, ReferenceModule> modules; std::vector<ReferenceExport> exports; Module macros; std::vector<Source> macroSources; };
Compilation loadProgram(const PackageGraph& graph, const std::string& entry, const std::optional<std::filesystem::path>& testFile = {}, const SourceOverlay* overlays = nullptr,
    ParseCache* parseCache = nullptr, bool editorProbe = false, AnalysisDiagnostics* diagnostics = nullptr, EditorProbeEnvironment* probe = nullptr,
    ReferenceCatalog* reference = nullptr);
Compilation loadStandardReference(ReferenceCatalog& reference, Configuration configuration = {}, ParseCache* parseCache = nullptr);
Compilation loadLooseProgram(std::vector<Source> sources, AnalysisDiagnostics* diagnostics = nullptr, ParseCache* parseCache = nullptr,
    Configuration configuration = {});
struct EditorFileSyntax { std::string text; Module syntax; std::vector<ExpressionExpansion> expressions; std::optional<std::string> catalogKey{}; };
struct EditorParseCache { std::map<std::filesystem::path, EditorFileSyntax> files; };
struct EditorDeclaration { std::size_t file; std::string name; EditorSymbol symbol; bool visible; };
struct EditorImport { ImportKind kind; std::vector<std::string> path; EditorSymbol symbol; bool automatic{}; std::optional<MacroKind> macro{}; std::string module{}, generator{}; };
struct EditorNamespace { std::string module; std::vector<EditorSymbol> members; };
struct EditorMacro { MacroKind kind; EditorSymbol symbol; };
struct EditorDefinition { Span use; std::filesystem::path path; Span target; EditorSymbol symbol; };
struct EditorModuleIndex {
    std::vector<EditorSymbol> visible;
    std::vector<EditorMacro> macros;
    std::vector<EditorImport> imports;
    std::vector<EditorDefinition> definitions;
    std::set<std::string> occupied;
    std::map<std::string, EditorNamespace> namespaces;
};
std::vector<EditorDeclaration> editorDeclarations(const Module& syntax, std::span<const Source> sources, bool generatedOnly = false);
const Module& editorFileSyntax(const Source& source, EditorParseCache& cache);
Module editorConfiguredSyntax(const Source& source, const Configuration& configuration, EditorParseCache& cache);
std::string editorCatalogKey(const Source& source, EditorParseCache& cache);
std::shared_ptr<EditorProbeEnvironment> prepareEditorProbe(const PackageGraph& graph, const std::optional<std::filesystem::path>& testFile,
    const SourceOverlay& overlays, EditorParseCache& cache);
bool queryEditorProbe(EditorProbeEnvironment& environment, Source source, EditorProbe& probe, EditorParseCache& cache);
EditorModuleIndex indexModule(const PackageGraph& graph, const std::filesystem::path& path, const SourceOverlay& overlays, EditorParseCache& cache);
}

namespace lyra {
namespace fs = std::filesystem;
namespace {

struct LinkedDeclaration { SourceAnchor anchor; bool visible; };
enum class SymbolKind { Type, Callable, Constant, Extension, Module, Deferred };
struct Symbol {
    std::string name;
    SymbolKind kind;
    bool visible, imported{};
    std::vector<LinkedDeclaration> targets{};
    std::optional<SourceAnchor> renameTarget{};
};
struct Space {
    const ResolvedPackage* package;
    std::map<std::string, Symbol> definitions{};
    std::map<std::string, Import> exports{};
};

struct ImportTarget { std::string package, module; fs::path directory; };
using SymbolDependencies = std::map<std::string, std::set<std::string>>;
using TypedExports = std::set<std::pair<std::string, std::string>>;

fs::path standardRoot() { return sdkRoot() / "share" / "lyra" / "std"; }

std::vector<fs::path> sourcePaths(const fs::path& directory, const SourceOverlay* overlays, bool strict, bool recursive = true,
    const ResolvedPackage* package = nullptr) {
    std::set<fs::path> paths;
    auto excluded = [&](const fs::path& path) {
        return package && package->generation && inactiveGeneratedPath(package->generation.get(), pathText(path.lexically_relative(package->root)));
    };
    if (excluded(directory)) return {};
    auto first = fs::is_directory(directory) ? fs::recursive_directory_iterator(directory) : fs::recursive_directory_iterator{};
    for (auto item = std::move(first); item != fs::recursive_directory_iterator{}; ++item) {
        checkAnalysisCancellation();
        if (excluded(item->path())) { item.disable_recursion_pending(); continue; }
        if (item->is_symlink() && strict) throw Diagnostic{"LYI0001", "源码不允许符号链接：" + pathText(item->path())};
        if (item->is_directory() && (!recursive || pathText(item->path().filename()).starts_with('.'))) { item.disable_recursion_pending(); continue; }
        if (!item->is_symlink() && item->is_regular_file() && item->path().extension() == ".ly") paths.insert(item->path());
    }
    if (overlays) for (const auto& [path, text] : *overlays) {
        auto relative = path.lexically_relative(directory);
        if (relative.empty() || relative == "." || *relative.begin() == ".." || path.extension() != ".ly") continue;
        if (!recursive && relative.has_parent_path()) continue;
        if (std::ranges::any_of(relative, [](const auto& part) { return pathText(part).starts_with('.'); })) continue;
        if (excluded(path)) continue;
        paths.insert(path);
    }
    return {paths.begin(), paths.end()};
}

std::string directoryModule(std::string prefix, const fs::path& directory, const fs::path& source) {
    auto relative = source.parent_path().lexically_relative(directory);
    if (relative != ".") prefix += '/' + pathText(relative);
    return prefix;
}

std::optional<std::string> inactiveGeneratedModule(const ResolvedPackage& package, const fs::path& directory) {
    if (!package.generation) return {};
    auto relative = fs::path("src") / directory;
    if (auto reason = inactiveGeneratedPath(package.generation.get(), pathText(relative))) return reason;
    for (const auto& [name, task] : package.generation->tasks) {
        if (package.generation->enabled(name)) continue;
        for (const auto& output : task.outputs) {
            auto file = fromUtf8(output.path);
            if (!output.directory && file.extension() == ".ly" && file.parent_path() == relative)
                return inactiveGeneratedPath(package.generation.get(), output.path);
        }
    }
    return {};
}

std::optional<std::string_view> moduleGenerator(const ResolvedPackage& package, const fs::path& directory, const Source& source, Span span) {
    if (!package.generation) return {};
    std::optional<std::string_view> owner;
    bool handwritten = false;
    const auto& tasks = package.generation->tasks;
    auto path = package.root / "src" / directory;
    if (!fs::is_directory(path)) return {};
    for (const auto& file : fs::directory_iterator(path)) {
        if (file.path().extension() != ".ly" || file.is_directory()) continue;
        auto relative = pathText(file.path().lexically_relative(package.root));
        if (inactiveGeneratedPath(package.generation.get(), relative)) continue;
        auto generated = generationOwner(tasks, relative);
        if (generated && owner && generated != owner) throw at(source, span, "LYGEN0001", "生成模块中的 Lyra 文件需要同一任务：" + pathText(path));
        if (generated) owner = generated;
        else handwritten = true;
    }
    if (owner && handwritten) throw at(source, span, "LYGEN0001", "生成模块目录包含手写 Lyra 文件：" + pathText(path));
    return owner;
}

const std::string& declarationGroup(const Function& function) {
    return function.owner ? function.owner->text : function.extensionGroup ? function.extensionGroup->text : function.name.text;
}

ImportTarget importTarget(const Source& source, const ResolvedPackage& from, std::span<const Identifier> path,
    const std::map<std::string, std::string>& prefixes) {
    const auto& first = path.front();
    auto package = from.id;
    std::size_t firstDir = 1;
    if (first.text == "std") {
        if (path.size() < 2) throw at(source, first.span, "LYN0003", "请在 std 后指定标准库模块，例如 import std.http");
        package = "$std/" + path[1].text;
        firstDir = 2;
    } else if (first.text != "self") {
        auto found = from.dependencies.find(first.text);
        if (found == from.dependencies.end()) throw at(source, first.span, "LYN0003", "清单没有此依赖简称：" + first.text);
        package = found->second;
    }
    auto prefix = prefixes.find(package);
    if (prefix == prefixes.end()) throw at(source, first.span, "LYN0003", "导入的包不在当前编译阶段：" + package);
    ImportTarget target{std::move(package), prefix->second, {}};
    for (auto index = firstDir; index < path.size(); ++index) {
        target.module += '/' + path[index].text;
        target.directory /= fromUtf8(path[index].text);
    }
    return target;
}

struct Linker {
    const std::vector<Source>& sources;
    std::map<std::string, Space>& spaces;
    const std::map<std::string, std::string>& prefixes;
    std::string entry;
    std::vector<NameReference>& references;
    bool indexing;
    bool macroPhase{};
    const TypedExports* typedExports{};
    std::map<std::size_t, std::map<std::string, Import>> fileImports{};
    std::map<const Import*, Symbol> resolvedImports{};
    bool documenting{};
    mutable std::map<std::string, std::optional<std::string_view>> generatedModules{};
    const Module* activeSyntax{};

    void declare(std::size_t file, Identifier& id, bool visible, bool rewriteName, SymbolKind kind = SymbolKind::Type) {
        auto scope = sources[file].moduleId;
        auto& defs = spaces.at(scope).definitions;
        bool callable = kind == SymbolKind::Callable;
        auto name = scope == entry && callable && id.text == "main" ? id.text : scope + "::" + id.text;
        auto [symbol, inserted] = defs.try_emplace(id.text, Symbol{name, kind, visible});
        if (!inserted) {
            if (!callable || symbol->second.kind != SymbolKind::Callable || name == "main") throw at(sources[file], id.span, "LYN0002", "名称已声明：" + id.text);
            symbol->second.visible |= visible;
        }
        if (indexing || documenting) symbol->second.targets.push_back({{file, id.span}, visible});
        if (indexing) references.push_back({{file, id.span}, {file, id.span}, {}});
        if (rewriteName) id.text = std::move(name);
    }

    std::optional<Symbol> exported(const Space& space, const std::string& name, std::set<const Import*>& active) const {
        if (auto hit = space.definitions.find(name); hit != space.definitions.end() && hit->second.visible) {
            auto result = hit->second;
            result.imported = true;
            std::erase_if(result.targets, [](const auto& target) { return !target.visible; });
            return result;
        }
        if (auto use = space.exports.find(name); use != space.exports.end()) {
            auto result = resolve(use->second, active);
            if (indexing && use->second.alias.span != use->second.member->span)
                result.renameTarget = SourceAnchor{use->second.file, use->second.alias.span};
            return result;
        }
        return {};
    }

    std::optional<Symbol> deferred(const std::string& module, const std::string& name) const {
        if (!typedExports || !typedExports->contains({module, name})) return {};
        return Symbol{std::string(pendingTypedDeclaration) + module + "::" + name, SymbolKind::Deferred, true};
    }

    Symbol resolve(const Import& use, std::set<const Import*>& active) const {
        const auto& source = sources[use.file];
        if (!active.insert(&use).second) throw at(source, use.alias.span, "LYN0004", "重导出形成循环：" + use.alias.text);
        auto target = importTarget(source, *spaces.at(source.moduleId).package, use.path, prefixes);
        auto found = spaces.find(target.module);
        auto code = macroPhase ? "LYM0004" : "LYN0003";
        const auto& owner = *spaces.at(source.moduleId).package;
        if (owner.generation && owner.id == target.package) {
            if (use.generator) {
                auto task = owner.generation->tasks.find(use.generator->text);
                if (task != owner.generation->tasks.end() && !owner.generation->enabled(task->first))
                    throw at(source, use.generator->span, "LYGEN0001", "生成任务 " + task->first + " 在当前配置下停用（cfg: " + *task->second.condition + "）");
            }
            auto relative = pathText(fs::path("src") / target.directory);
            if (auto reason = inactiveGeneratedPath(owner.generation.get(), relative))
                throw at(source, use.path.back().span, "LYGEN0001", std::move(*reason));
        }
        if (found == spaces.end()) {
            if (const auto* package = packagesForImport(target.package))
                if (auto reason = inactiveGeneratedModule(*package, target.directory))
                    throw at(source, use.path.back().span, "LYGEN0001", std::move(*reason));
            auto error = at(source, use.path.back().span, code, "找不到导入的模块：" + use.path.back().text);
            auto rootSize = use.path.front().text == "std" ? 2u : 1u;
            if (!use.member && use.path.size() > rootSize) {
                const auto parent = spaces.find(target.module.substr(0, target.module.rfind('/')));
                if (parent != spaces.end() && (parent->second.definitions.contains(use.path.back().text) || parent->second.exports.contains(use.path.back().text))) {
                    auto name = editorSpelling(source, use.path.back());
                    auto alias = use.alias.span == use.path.back().span ? "" : " as " + editorSpelling(source, use.alias);
                    error.message = "此路径指向声明而非模块；请选择 .{" + name + alias + '}';
                }
            }
            throw error;
        }
        const bool samePackage = owner.id == target.package;
        if (use.generator && !samePackage) throw at(source, use.generator->span, "LYGEN0001", "generated 只能用于同包的生成模块");
        if (samePackage && (owner.generation || use.generator)) {
            auto cached = generatedModules.find(target.module);
            if (cached == generatedModules.end())
                cached = generatedModules.emplace(target.module, moduleGenerator(owner, target.directory, source, use.path.back().span)).first;
            auto producer = cached->second;
            if (use.generator) {
                if (producer != use.generator->text) throw at(source, use.generator->span, "LYGEN0001",
                    producer ? "模块由生成任务 " + std::string(*producer) + " 负责" : "此模块没有生成任务");
            } else if (producer && !generationOwner(owner.generation->tasks, pathText(source.path.lexically_relative(owner.root)))) {
                throw at(source, use.path.front().span, "LYGEN0001", "请用 import generated(\"" + std::string(*producer) + "\") 标明模块的生成任务");
            }
        }
        if (!use.member) return {std::move(target.module), SymbolKind::Module, false, true, {}, SourceAnchor{use.file, use.alias.span}};
        if (auto symbol = exported(found->second, use.member->text, active)) return std::move(*symbol);
        if (auto symbol = deferred(target.module, use.member->text)) return std::move(*symbol);
        auto error = at(source, use.member->span, code, "目标模块没有可用的公开声明：" + use.member->text);
        if (activeSyntax) noteInactiveDeclaration(error, sources, *activeSyntax, target.module, use.member->text, true);
        throw error;
    }

    const ResolvedPackage* packagesForImport(const std::string& package) const {
        auto prefix = prefixes.find(package);
        if (prefix == prefixes.end()) return nullptr;
        auto space = spaces.find(prefix->second);
        return space == spaces.end() ? nullptr : space->second.package;
    }

    Symbol resolve(const Import& use) const {
        std::set<const Import*> active;
        return resolve(use, active);
    }

    void validateImport(const Import& use) {
        auto result = [&] {
            try { return resolve(use); }
            catch (const Diagnostic&) {
                if (!macroPhase || use.file < 2) throw;
                return Symbol{"$unexpanded::" + use.alias.text, SymbolKind::Callable, false, true};
            }
        }();
        if (indexing && result.kind == SymbolKind::Module) {
            auto anchor = *result.renameTarget;
            references.push_back({anchor, anchor, anchor, EditorKind::Module});
        } else if (indexing && result.targets.size() == 1) {
            auto target = result.targets.front().anchor;
            references.push_back({{use.file, use.member->span}, target, result.renameTarget});
            if (use.alias.span != use.member->span) {
                result.renameTarget = SourceAnchor{use.file, use.alias.span};
                references.push_back({*result.renameTarget, target, result.renameTarget});
            }
        }
        resolvedImports.emplace(&use, std::move(result));
    }

    void addImport(const Import& use) {
        const auto& source = sources[use.file];
        auto& space = spaces.at(source.moduleId);
        auto& imports = use.isPublic ? space.exports : fileImports[use.file];
        if (space.definitions.contains(use.alias.text) || space.exports.contains(use.alias.text) || !imports.emplace(use.alias.text, use).second)
            throw at(source, use.alias.span, "LYN0002", "导入名称已被使用：" + use.alias.text);
    }

    std::optional<Symbol> lookup(std::size_t file, const std::string& name) const {
        auto binding = [&](const Import& use) {
            if (auto found = resolvedImports.find(&use); found != resolvedImports.end()) return found->second;
            auto symbol = resolve(use);
            if (indexing && use.member && use.alias.span != use.member->span) symbol.renameTarget = SourceAnchor{use.file, use.alias.span};
            return symbol;
        };
        for (auto current = std::optional(file); current; current = sources[*current].importParent) {
            if (auto imports = fileImports.find(*current); imports != fileImports.end())
                if (auto use = imports->second.find(name); use != imports->second.end()) return binding(use->second);
        }
        const auto& space = spaces.at(sources[file].moduleId);
        if (auto found = space.definitions.find(name); found != space.definitions.end()) return found->second;
        if (auto use = space.exports.find(name); use != space.exports.end()) return binding(use->second);
        return deferred(sources[file].moduleId, name);
    }

    std::optional<Symbol> exported(const std::string& module, const std::string& name) const {
        std::set<const Import*> active;
        if (auto symbol = exported(spaces.at(module), name, active)) return symbol;
        return deferred(module, name);
    }

    TypeForm linkType(std::size_t file, TypeForm form, Span span, std::span<const Identifier> parameters,
        std::set<std::string>* needs = nullptr) const {
        auto parameter = [&](const std::string& name) { return std::ranges::find(parameters, name, &Identifier::text) != parameters.end(); };
        auto qualified = [&](const std::string& alias, const std::string& name) -> std::optional<Symbol> {
            if (parameter(alias)) return {};
            auto scope = lookup(file, alias);
            if (!scope || scope->kind != SymbolKind::Module) return {};
            if (auto symbol = exported(scope->name, name); symbol && (symbol->kind == SymbolKind::Type || symbol->kind == SymbolKind::Deferred)) return symbol;
            auto error = at(sources[file], span, "LYN0003", "模块没有可用的公开类型：" + alias + '.' + name);
            if (activeSyntax) noteInactiveDeclaration(error, sources, *activeSyntax, scope->name, name, true);
            throw error;
        };
        const bool dynamic = form.name.starts_with("$dyn:");
        auto name = dynamic ? form.name.substr(5) : form.name;
        std::optional<Symbol> target;
        if (name.starts_with("$assoc:") && form.arguments.front().arguments.empty()) {
            target = qualified(form.arguments.front().name, name.substr(7));
            if (target) form.arguments.clear();
        } else if (auto dot = name.find('.'); dot != name.npos) {
            target = qualified(name.substr(0, dot), name.substr(dot + 1));
        } else if (!name.starts_with('$') && (dynamic || !parameter(name))) {
            target = lookup(file, name);
            if (target && target->kind != SymbolKind::Type && target->kind != SymbolKind::Deferred) target.reset();
        }
        if (target) {
            if (needs) needs->insert(target->name);
            form.name = dynamic ? "$dyn:" + target->name : target->name;
        }
        for (auto& part : form.arguments) part = linkType(file, std::move(part), span, parameters, needs);
        return form;
    }

    void indexTypeNames(std::size_t file, Span span, std::span<const Identifier> parameters) {
        const auto& source = sources[file];
        auto text = std::string_view(source.text).substr(span.begin, span.end - span.begin);
        auto tokens = syntaxTokens(sourceText(source.path, std::string(text), {}), false, true);
        auto spelling = [&](std::size_t index) { const auto token = tokens[index].span; return text.substr(token.begin, token.end - token.begin); };
        auto identifier = [&](std::size_t index) {
            auto word = spelling(index);
            return std::string(word.starts_with('`') ? word.substr(1, word.size() - 2) : word);
        };
        auto anchor = [&](std::size_t index) {
            auto token = tokens[index].span;
            return SourceAnchor{file, {span.begin + token.begin, span.begin + token.end}};
        };
        auto indexSymbol = [&](std::size_t index, const Symbol& symbol) {
            if (symbol.kind == SymbolKind::Type && symbol.targets.size() == 1)
                references.push_back({anchor(index), symbol.targets.front().anchor, symbol.renameTarget});
        };
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index].kind != "name" || (index > 0 && spelling(index - 1) == ".") ||
                (index + 1 < tokens.size() && spelling(index + 1) == "=")) continue;
            auto name = identifier(index);
            if (auto parameter = std::ranges::find(parameters, name, &Identifier::text); parameter != parameters.end()) {
                references.push_back({anchor(index), {file, parameter->span}, {}, EditorKind::TypeParameter});
                continue;
            }
            auto symbol = lookup(file, name);
            if (!symbol) continue;
            if (symbol->kind == SymbolKind::Module && index + 2 < tokens.size() && spelling(index + 1) == "." && tokens[index + 2].kind == "name") {
                references.push_back({anchor(index), *symbol->renameTarget, symbol->renameTarget, EditorKind::Module});
                if (auto member = exported(symbol->name, identifier(index + 2))) indexSymbol(index + 2, *member);
            } else indexSymbol(index, *symbol);
        }
    }

    void collect(Module& syntax, bool rewriteNames) {
        activeSyntax = &syntax;
        for (auto& trait : syntax.traits) declare(trait.file, trait.name, trait.isPublic, rewriteNames);
        for (auto& record : syntax.aggregates) declare(record.file, record.name, record.isPublic, rewriteNames);
        for (auto& item : syntax.enums) declare(item.file, item.name, item.isPublic, rewriteNames);
        for (auto& item : syntax.exceptions) declare(item.file, item.name, item.isPublic, rewriteNames);
        for (auto& item : syntax.aliases) declare(item.file, item.name, item.isPublic, rewriteNames);
        for (auto& extension : syntax.extensions) declare(extension.file, extension.name, extension.isPublic, rewriteNames, SymbolKind::Extension);
        for (auto& fn : syntax.functions) if (!fn.owner && !fn.extensionGroup)
            declare(fn.file, fn.name, fn.isPublic, rewriteNames, fn.constant == ConstKind::Value ? SymbolKind::Constant : SymbolKind::Callable);
        for (bool shared : {true, false}) for (const auto& use : syntax.imports)
            if (use.kind == ImportKind::Runtime && use.isPublic == shared) addImport(use);
    }

    void rewrite(Module& syntax, SymbolDependencies* dependencies = nullptr, AnalysisDiagnostics* diagnostics = nullptr) {
        collect(syntax, true);
        if (macroPhase) {
            auto& scope = spaces.at("$macroImplementation");
            for (const auto& [name, symbol] : spaces.at("$macroPrelude").definitions)
                if (lookup(1, name) || !scope.definitions.emplace(name, symbol).second)
                    throw at(sources[1], {0, 0}, "LYM0002", "宏预定义名称不能被重定义：" + name);
        }
        for (const auto& [module, space] : spaces) for (const auto& [name, use] : space.exports) validateImport(use);
        for (const auto& [file, imports] : fileImports) for (const auto& [name, use] : imports) validateImport(use);
        std::set<std::string>* needs{};
        auto group = [&](const auto& name) { if (dependencies) needs = &(*dependencies)[name]; };
        std::map<std::string, std::vector<std::string>> moduleExtensions;
        std::map<std::string, std::set<std::string>> moduleOperators;
        if (dependencies) {
            for (const auto& extension : syntax.extensions)
                moduleExtensions[sources[extension.file].moduleId].push_back(extension.name.text);
            for (const auto& function : syntax.functions) if (function.operation && !function.hasReceiver)
                moduleOperators[sources[function.file].moduleId].insert(function.name.text);
        }
        auto nominalGroup = [&](const auto& item) {
            group(item.name.text);
            if (auto found = moduleOperators.find(sources[item.file].moduleId); found != moduleOperators.end())
                needs->insert(found->second.begin(), found->second.end());
        };
        auto renameTypeIn = [&](std::size_t file, Identifier& type, std::span<const Identifier> parameters = {}) {
            if (indexing && type.span.end > type.span.begin) indexTypeNames(file, type.span, parameters);
            type.text = mapTypeNames(linkType(file, typeForm(type.text), type.span, parameters, needs), [](const auto& name) { return name; });
        };
        syntax.importedExtensions.resize(sources.size());
        if (!syntax.extensions.empty()) for (std::size_t file = 0; file < sources.size(); ++file) {
            std::set<std::string> groups;
            std::set<std::string> names;
            for (const auto& [name, use] : spaces.at(sources[file].moduleId).exports) names.insert(name);
            for (auto current = std::optional(file); current; current = sources[*current].importParent)
                if (auto imports = fileImports.find(*current); imports != fileImports.end())
                    for (const auto& [name, use] : imports->second) names.insert(name);
            for (const auto& name : names) if (auto symbol = lookup(file, name); symbol->kind == SymbolKind::Extension) groups.insert(symbol->name);
            syntax.importedExtensions[file].assign(groups.begin(), groups.end());
        }
        auto renameBounds = [&](const auto& declaration, auto& bounds) {
            for (auto& bound : bounds) {
                renameTypeIn(declaration.file, bound.trait);
                for (auto& binding : bound.bindings) renameTypeIn(declaration.file, binding.type, declaration.typeParameters);
            }
        };
        for (auto& extension : syntax.extensions) {
            group(extension.name.text);
            renameTypeIn(extension.file, extension.receiver, extension.typeParameters);
            renameBounds(extension, extension.bounds);
        }
        for (auto& record : syntax.aggregates) {
            nominalGroup(record);
            renameBounds(record, record.bounds);
            for (auto& field : record.fields) {
                renameTypeIn(record.file, field.type, record.typeParameters);
                if (needs && field.defaultValue) needs->insert(syntax.functions[field.defaultValue->function].name.text);
            }
            for (auto& member : record.associated) renameTypeIn(record.file, member.type, record.typeParameters);
        }
        for (auto& item : syntax.enums) {
            nominalGroup(item);
            renameBounds(item, item.bounds);
            for (auto& entry : item.cases) for (auto& field : entry.fields) renameTypeIn(item.file, field.type, item.typeParameters);
        }
        for (auto& item : syntax.attachments) {
            const auto& definitions = spaces.at(sources[item.file].moduleId).definitions;
            if (auto found = definitions.find(item.name.text); found != definitions.end() && found->second.kind == SymbolKind::Type) {
                if (indexing && found->second.targets.size() == 1)
                    references.push_back({{item.file, item.name.span}, found->second.targets.front().anchor});
                item.name.text = found->second.name;
            }
            group(item.name.text);
            renameBounds(item, item.bounds);
            renameBounds(item, item.conformance);
        }
        for (auto& alias : syntax.aliases) {
            group(alias.name.text);
            renameTypeIn(alias.file, alias.target, alias.typeParameters);
        }
        for (auto& trait : syntax.traits) {
            group(trait.name.text);
            for (auto& method : trait.methods) {
                auto parameters = trait.associated;
                parameters.insert(parameters.end(), method.typeParameters.begin(), method.typeParameters.end());
                renameTypeIn(trait.file, method.result, parameters);
                for (auto& parameter : method.parameters) renameTypeIn(trait.file, parameter.type, parameters);
                for (auto& bound : method.bounds) {
                    renameTypeIn(trait.file, bound.trait);
                    for (auto& binding : bound.bindings) renameTypeIn(trait.file, binding.type, parameters);
                }
                if (method.defaultFunction) {
                    method.defaultFunction->text = spaces.at(sources[trait.file].moduleId).definitions.at(method.defaultFunction->text).name;
                    if (needs) needs->insert(method.defaultFunction->text);
                }
            }
        }
        for (auto& fn : syntax.functions) {
            checkAnalysisCancellation();
            rewriteFunction(fn, syntax, dependencies, moduleExtensions, diagnostics);
        }
    }

    void rewriteFunction(Function& fn, const Module& syntax, SymbolDependencies* dependencies = nullptr,
        const std::map<std::string, std::vector<std::string>>& moduleExtensions = {}, AnalysisDiagnostics* diagnostics = nullptr) {
            std::set<std::string>* needs{};
            auto rename = [&](Identifier& name) {
                const auto& definitions = spaces.at(sources[fn.file].moduleId).definitions;
                if (auto found = definitions.find(name.text); found != definitions.end()) name.text = found->second.name;
            };
            auto renameTypeIn = [&](std::size_t file, Identifier& type, std::span<const Identifier> parameters = {}) {
                if (indexing && type.span.end > type.span.begin) indexTypeNames(file, type.span, parameters);
                type.text = mapTypeNames(linkType(file, typeForm(type.text), type.span, parameters, needs), [](const auto& name) { return name; });
            };
            auto renameType = [&](Identifier& name) {
                if (!fn.traitOwner) { renameTypeIn(fn.file, name, fn.typeParameters); return; }
                auto owner = *fn.traitOwner;
                rename(owner);
                const auto& associated = std::ranges::find(syntax.traits, owner.text, [](const Trait& trait) { return trait.name.text; })->associated;
                auto parameters = fn.typeParameters;
                parameters.insert(parameters.end(), associated.begin(), associated.end());
                renameTypeIn(fn.file, name, parameters);
                name.text = mapTypeNames(typeForm(name.text), [&](const std::string& part) {
                    return std::ranges::find(associated, part, &Identifier::text) == associated.end() ? part : "$assoc:" + part + "<$Self>";
                });
            };
            if (fn.owner) rename(*fn.owner);
            if (fn.extensionGroup) rename(*fn.extensionGroup);
            if (dependencies) needs = &(*dependencies)[declarationGroup(fn)];
            if (needs) {
                for (const auto& name : syntax.importedExtensions[fn.file]) needs->insert(name);
                if (auto found = moduleExtensions.find(sources[fn.file].moduleId); found != moduleExtensions.end())
                    needs->insert(found->second.begin(), found->second.end());
                if (auto core = moduleExtensions.find(coreModule); core != moduleExtensions.end())
                    needs->insert(core->second.begin(), core->second.end());
            }
            for (auto& bound : fn.bounds) {
                renameTypeIn(fn.file, bound.trait);
                for (auto& binding : bound.bindings) renameType(binding.type);
            }
            if (!fn.result.text.empty()) renameType(fn.result);
            for (auto& type : fn.throwsTypes) renameType(type);
            for (auto& param : fn.parameters) renameType(param.type);
            auto link = [&](Identifier& name, const Symbol& symbol) {
                if (symbol.kind == SymbolKind::Module) {
                    name.moduleAlias = symbol.renameTarget;
                    name.linked = symbol.name;
                    return;
                }
                name.linked = symbol.name;
                name.exportedOnly = symbol.imported;
                name.renameTarget = symbol.renameTarget;
                if (needs) needs->insert(symbol.name);
            };
            auto reference = [&](Identifier& name, std::optional<SymbolKind> kind = {}) {
                if (auto type = sources[fn.file].typeReferenceAt(name.span); !type.empty()) {
                    auto separator = type.rfind("::");
                    auto module = std::string(type.substr(0, separator));
                    auto scope = spaces.find(module);
                    if (scope != spaces.end()) {
                        auto found = scope->second.definitions.find(name.text);
                        if (found != scope->second.definitions.end() && found->second.name == type && found->second.kind == SymbolKind::Type &&
                            (found->second.visible || module == sources[fn.file].moduleId)) {
                            link(name, found->second);
                            return;
                        }
                    }
                    throw at(sources[fn.file], name.span, "LYN0003", "宏引用的类型在此处不可见：" + name.text);
                }
                if (name.internalReference) {
                    if (needs) needs->insert(name.linked);
                    return;
                }
                if (auto found = lookup(fn.file, name.text)) {
                    if (!kind || found->kind == *kind) link(name, *found);
                }
                else if (!kind && name.text == "main") name.linked = sources[fn.file].moduleId + "::main";
            };
            auto qualify = [&](const Identifier& alias, Identifier& name, std::optional<SymbolKind> kind = {}) {
                if (!sources[fn.file].typeReferenceAt(alias.span).empty()) return false;
                auto scope = lookup(fn.file, alias.text);
                if (!scope || scope->kind != SymbolKind::Module) return false;
                name.moduleMember = true;
                if (auto found = exported(scope->name, name.text); found && (!kind || found->kind == *kind) && found->kind != SymbolKind::Extension) link(name, *found);
                return true;
            };
            auto qualifyReceiver = [&](ExprId receiver, Identifier& name, std::optional<SymbolKind> kind = {}) {
                if (auto* alias = std::get_if<Identifier>(&fn.expressions[receiver].node)) qualify(*alias, name, kind);
            };
            auto renamePattern = [&](auto&& self, Pattern& pattern) -> void {
                if (auto* name = std::get_if<PatternName>(&pattern.node)) {
                    if (name->module) {
                        reference(*name->module, SymbolKind::Module);
                        qualify(*name->module, *name->owner, SymbolKind::Type);
                    } else if (name->owner && qualify(*name->owner, name->name, name->labels ? SymbolKind::Type : SymbolKind::Constant)) {
                        name->module = std::exchange(name->owner, {});
                        reference(*name->module, SymbolKind::Module);
                    } else if (name->owner) reference(*name->owner, SymbolKind::Type);
                    else if (name->labels) reference(name->name, SymbolKind::Type);
                    else if (!name->escaped) reference(name->name, SymbolKind::Constant);
                }
                for (auto& part : pattern.parts) self(self, part);
            };
            auto rewriteExpression = [&](Expr& expr) {
                if (auto* name = std::get_if<Identifier>(&expr.node)) reference(*name);
                auto renameQualifier = [&](TypeQualifier& owner) {
                    if (owner.moduleReceiver) qualifyReceiver(*owner.moduleReceiver, owner.name, SymbolKind::Type);
                    else if (!genericParameter(fn, owner.name.text) || !sources[fn.file].typeReferenceAt(owner.name.span).empty()) reference(owner.name);
                    for (auto& type : owner.arguments) renameType(type);
                };
                if (auto* member = std::get_if<Member>(&expr.node)) qualifyReceiver(member->receiver, member->name);
                if (auto* member = std::get_if<QualifiedMember>(&expr.node)) renameQualifier(member->owner);
                if (auto* call = std::get_if<Call>(&expr.node)) {
                    if (call->typeOwner) renameQualifier(*call->typeOwner);
                    else if (call->receiver) qualifyReceiver(*call->receiver, call->name);
                    else if (!call->function) reference(call->name);
                    for (auto& type : call->typeArguments) renameType(type);
                }
                if (auto* binding = std::get_if<Binding>(&expr.node); binding && binding->annotation) renameType(*binding->annotation);
                if (auto* binding = std::get_if<PatternBinding>(&expr.node)) {
                    if (binding->annotation) renameType(*binding->annotation);
                    renamePattern(renamePattern, binding->pattern);
                }
                if (auto* operation = std::get_if<TypeOperation>(&expr.node)) renameType(operation->type);
                if (auto* attempt = std::get_if<Attempt>(&expr.node)) for (auto& arm : attempt->arms) if (arm.binding) renameType(arm.binding->type);
                if (auto* match = std::get_if<Match>(&expr.node)) for (auto& arm : match->arms) renamePattern(renamePattern, arm.pattern);
                if (auto* loop = std::get_if<For>(&expr.node)) renamePattern(renamePattern, loop->item);
                if (auto* loop = std::get_if<While>(&expr.node); loop && loop->pattern) renamePattern(renamePattern, *loop->pattern);
                if (auto* lambda = std::get_if<Lambda>(&expr.node)) {
                    for (auto& param : lambda->parameters) if (param.type) renameType(*param.type);
                    if (lambda->result) renameType(*lambda->result);
                }
            };
            for (auto& expr : fn.expressions) {
                bool inBody = expr.span.begin >= fn.header.end;
                if (fn.incompleteBody && inBody) continue;
                try { rewriteExpression(expr); }
                catch (Diagnostic& error) {
                    if (!diagnostics || !inBody) throw;
                    diagnostics->add(std::move(error));
                    fn.incompleteBody = true;
                }
            }
    }
};

struct DeclarationTypes {
    const Linker& linker;
    std::map<std::string, TypeAlias> aliases;
    struct Shape { std::size_t arity; bool trait{}; std::set<std::string> members{}; };
    std::map<std::string, Shape> shapes;

    DeclarationTypes(const Linker& linker, const Module& syntax) : linker(linker) {
        auto name = [&](const auto& item) { return linker.sources[item.file].moduleId + "::" + item.name.text; };
        for (const auto& alias : syntax.aliases) aliases.emplace(name(alias), alias);
        for (const auto& item : syntax.aggregates) shapes.emplace(name(item), Shape{item.typeParameters.size()});
        for (const auto& item : syntax.enums) shapes.emplace(name(item), Shape{item.typeParameters.size()});
        for (const auto& item : syntax.exceptions) shapes.emplace(name(item), Shape{0});
        for (const auto& item : syntax.traits) {
            auto& shape = shapes.emplace(name(item), Shape{item.associated.size(), true}).first->second;
            for (const auto& member : item.associated) shape.members.insert(member.text);
        }
    }

    std::string fingerprint() const {
        llvm::SHA256 hash;
        auto text = [&](std::string_view value) { hash.update(std::to_string(value.size()) + ':'); hash.update(value); };
        auto import = [&](const std::string& name, const Import& use) {
            text("import"); text(name);
            text(std::to_string(use.path.size()));
            for (const auto& part : use.path) text(part.text);
            text(use.member ? use.member->text : "");
        };
        for (const auto& [scope, space] : linker.spaces) {
            text("module"); text(scope); text(space.package->id);
            for (const auto& [alias, dependency] : space.package->dependencies) {
                text("dependency"); text(alias); text(dependency);
            }
            for (const auto& [name, symbol] : space.definitions) if (symbol.kind == SymbolKind::Type) {
                text("type"); text(name); text(symbol.visible ? "public" : "private");
            }
            for (const auto& [name, use] : space.exports) import(name, use);
        }
        for (const auto& [file, imports] : linker.fileImports) {
            text("file"); text(pathText(linker.sources[file].path));
            for (const auto& [name, use] : imports) import(name, use);
        }
        for (const auto& [name, alias] : aliases) {
            text("alias"); text(name); text(alias.target.text); text(std::to_string(alias.typeParameters.size()));
            for (const auto& parameter : alias.typeParameters) text(parameter.text);
        }
        for (const auto& [name, shape] : shapes) {
            text("shape"); text(name); text(std::to_string(shape.arity)); text(shape.trait ? "trait" : "value");
            for (const auto& member : shape.members) text(member);
        }
        const auto digest = hash.final();
        return {reinterpret_cast<const char*>(digest.data()), digest.size()};
    }

    MacroType resolve(std::size_t file, const Identifier& annotation, std::span<const Identifier> parameters) const {
        std::vector<std::string> active;
        std::size_t visited = 0;
        using Bindings = std::map<std::string, MacroType>;
        auto visit = [&](auto&& self, const TypeForm& form, std::size_t from, Span span, const Bindings& generics, unsigned depth) -> MacroType {
            const auto& source = linker.sources[from];
            if (depth >= 128 || ++visited > 4096) throw at(source, span, "LYM0002", "声明类型查询超过嵌套或节点预算");
            auto make = [&](std::string kind, std::string name, std::string module = {}) {
                MacroType result{std::move(kind), std::move(name), std::move(module)};
                for (const auto& argument : form.arguments) result.arguments.push_back(self(self, argument, from, span, generics, depth + 1));
                return result;
            };
            const auto& name = form.name;
            if (name == "$never") return make("builtin", "Never");
            if (functionTypeForm(name)) return make("function", "");
            if (name.starts_with("$assoc:")) return make("projection", name.substr(7));
            if (name.starts_with("$bind:")) return make("binding", name.substr(6));
            const bool dynamic = name.starts_with("$dyn:");
            auto lookup = dynamic ? name.substr(5) : name;
            if (!dynamic && form.arguments.empty()) if (auto parameter = generics.find(name); parameter != generics.end()) return parameter->second;
            if (auto separator = lookup.rfind("::"); separator != lookup.npos) {
                if (!dynamic) if (auto alias = aliases.find(lookup); alias != aliases.end()) {
                    const auto& target = alias->second;
                    if (form.arguments.size() != target.typeParameters.size()) throw at(source, span, "LYT0003", "类型别名的类型实参数量不符：" + lookup);
                    Bindings mapped;
                    for (std::size_t slot = 0; slot < form.arguments.size(); ++slot)
                        mapped.emplace(target.typeParameters[slot].text, self(self, form.arguments[slot], from, span, generics, depth + 1));
                    if (std::ranges::find(active, lookup) != active.end()) throw at(source, span, "LYT0003", "透明类型别名形成循环：" + lookup);
                    active.push_back(lookup);
                    auto linked = linker.linkType(target.file, typeForm(target.target.text), target.target.span, target.typeParameters);
                    auto result = self(self, linked, target.file, target.target.span, mapped, depth + 1);
                    active.pop_back();
                    return result;
                }
                auto shape = shapes.find(lookup);
                if (shape == shapes.end() || shape->second.trait != dynamic || shape->second.arity != form.arguments.size())
                    throw at(source, span, "LYT0003", "找不到类型或类型实参数量不符：" + lookup);
                if (dynamic) for (const auto& binding : form.arguments) if (!shape->second.members.contains(binding.name.substr(6)))
                    throw at(source, span, "LYG0007", "动态接口没有关联类型：" + binding.name.substr(6));
                auto module = lookup.substr(0, separator);
                auto standard = module.starts_with("$std/");
                if (standard) module = "std." + module.substr(5);
                else {
                    auto path = module.find('/');
                    auto prefix = linker.spaces.at(module).package->name;
                    module = path == std::string::npos ? std::move(prefix) : prefix + module.substr(path);
                    std::ranges::replace(module, '/', '.');
                }
                auto result = make(dynamic ? "dyn" : standard ? "standard" : "named", lookup.substr(separator + 2), std::move(module));
                result.linked = std::move(lookup);
                return result;
            }
            if (!dynamic) {
                if (form.arguments.empty() && isSdkManagedHandle(source, name)) return make("builtin", name);
                if (form.arguments.empty() && (numberType(name) || builtinException(name) || name == "Bool" || name == "String" || name == "Char" || name == "Bytes" || name == "Unit" || name == "Never" || name == "CPtr" || name == "CCallback" || name == "Any" || name == "Error" || name == "ChannelSendResult"))
                    return make("builtin", name);
                if (form.arguments.size() == 1 && (name == "List" || name == "FrozenList" || name == "Option" || name == "Range" || name == "Task" || name == "TaskLocal" || name == "Channel" || name == "TaskOutcome" || name == "ChannelReceiveResult"))
                    return make("builtin", name);
                if (form.arguments.size() == 2 && name == "Result") return make("builtin", name);
            }
            throw at(source, span, "LYT0003", "找不到类型或类型实参数量不符：" + lookup);
        };
        Bindings generics;
        for (const auto& param : parameters) generics.emplace(param.text, MacroType{"parameter", param.text, {}});
        auto linked = linker.linkType(file, typeForm(annotation.text), annotation.span, parameters);
        return visit(visit, linked, file, annotation.span, generics, 0);
    }
};

std::string parsedFileKey(const fs::path& path) {
    std::error_code error;
    auto canonical = fs::weakly_canonical(path, error);
    return pathText(error ? fs::absolute(path).lexically_normal() : canonical);
}

const RecoveredSyntax& cachedFileSyntax(const Source& source, ParseCache& cache) {
    auto key = parsedFileKey(source.path);
    auto found = cache.files.find(key);
    if (found != cache.files.end() && found->second.text == source.text) return found->second.parsed;
    if (cache.files.size() >= 4096) cache.files.clear();
    return cache.files.insert_or_assign(std::move(key), ParsedFileSyntax{source.text, recoverFileSyntax(source)}).first->second.parsed;
}

struct MacroImports {
    const std::vector<Source>& sources;
    const std::map<std::string, Space>& spaces;
    const std::map<std::string, const ResolvedPackage*>& packages;
    const std::map<std::string, std::string>& prefixes;
    const SourceOverlay* overlays;
    const PackageGraph& graph;
    std::map<std::tuple<std::string, ImportKind, std::string>, const Import*> aliases{};
    std::map<std::pair<const Import*, MacroKind>, std::optional<MacroOrigin>> bindings{};
    std::map<fs::path, bool> exports{};

    static ImportKind family(MacroKind kind) { return kind == MacroKind::Decorator ? ImportKind::Decorator : ImportKind::Macro; }

    bool present(const fs::path& path) const { return (overlays && overlays->contains(path)) || fs::is_regular_file(path); }

    std::optional<MacroOrigin> definition(const ResolvedPackage& package, const fs::path& directory, const Source& source,
        const Identifier& name, MacroKind kind, bool imported) {
        auto path = package.root / "src" / directory / ('.' + std::string(macroDirectory(kind))) / (name.text + ".ly");
        if (auto reason = inactiveGeneratedPath(package.generation.get(), pathText(path.lexically_relative(package.root))))
            throw at(source, name.span, "LYGEN0001", std::move(*reason));
        if (!present(path)) return {};
        auto relative = fs::weakly_canonical(path).lexically_relative(fs::canonical(package.root));
        if (relative.empty() || *relative.begin() == "..") throw at(source, name.span, "LYM0002", "宏实现必须位于声明包内");
        {
            auto found = exports.find(path);
            if (found == exports.end()) {
                auto size = overlays && overlays->contains(path) ? overlays->at(path).size() : fs::file_size(path);
                if (size > macroInputByteLimit) throw at(source, name.span, "LYM0002", "宏实现超过大小限制");
                auto implementation = loadSource(path, {}, overlays);
                std::vector<ExpressionExpansion> calls;
                auto code = parseConfiguredFile(implementation, 0, graph.configurationFor(package), &calls, true);
                auto entry = std::ranges::find_if(code.functions, [&](const auto& fn) {
                    return !fn.owner && !fn.extensionGroup && fn.name.text == name.text;
                });
                if (entry == code.functions.end()) return {};
                found = exports.emplace(path, entry->isPublic).first;
            }
            if (imported && !found->second) return {};
        }
        return MacroOrigin{std::move(path), package.id, name.text, imported, false, kind == MacroKind::TypedDeclaration};
    }

    std::optional<MacroOrigin> resolve(const Import& use, MacroKind kind, std::set<const Import*>& active) {
        auto key = std::pair{&use, kind};
        if (auto bound = bindings.find(key); bound != bindings.end()) return bound->second;
        const auto& source = sources[use.file];
        if (!active.insert(&use).second) throw at(source, use.alias.span, "LYM0004", "编译期宏重导出形成依赖环：" + use.alias.text);
        auto target = importTarget(source, *spaces.at(source.moduleId).package, use.path, prefixes);
        const auto& name = *use.member;
        std::optional<MacroOrigin> origin;
        if (auto alias = aliases.find({target.module, use.kind, name.text}); alias != aliases.end() && alias->second->isPublic)
            origin = resolve(*alias->second, kind, active);
        else if (auto provider = packages.find(target.package); provider != packages.end())
            origin = definition(*provider->second, target.directory, source, name, kind, true);
        active.erase(&use);
        return bindings.emplace(key, std::move(origin)).first->second;
    }

    void collect(const Module& syntax) {
        for (const auto& use : syntax.imports) if (use.kind != ImportKind::Runtime) {
            const auto& source = sources[use.file];
            if (!aliases.emplace(std::tuple{source.moduleId, use.kind, use.alias.text}, &use).second)
                throw at(source, use.alias.span, "LYN0002", "宏或装饰器导入名称已被使用：" + use.alias.text);
        }
        for (const auto& [name, use] : aliases) {
            std::set<const Import*> active;
            bool found = false;
            for (auto kind : macroKinds)
                if (family(kind) == use->kind) found |= resolve(*use, kind, active).has_value();
            if (!found) throw at(sources[use->file], use->member->span, "LYM0001", "找不到以 pub fn 导出的宏或装饰器：" + use->member->text);
        }
    }

    MacroOrigin resolve(const Source& source, const Identifier& name, MacroKind kind) {
        auto fail = [&] { return at(source, name.span, "LYM0001", "找不到此位置所需的" + std::string(kind == MacroKind::Decorator ? "装饰器 @" : kind == MacroKind::Expression ? "表达式宏 #" : "声明宏 #") + name.text); };
        auto find = [&](auto lookup) -> std::optional<MacroOrigin> {
            auto ordinary = lookup(kind);
            if (kind != MacroKind::Declaration) return ordinary;
            auto typed = lookup(MacroKind::TypedDeclaration);
            if (typed && ordinary) throw at(source, name.span, "LYM0001", "同一作用域有同名的普通声明宏和类型宏：" + name.text);
            return typed ? std::move(typed) : std::move(ordinary);
        };
        if (auto alias = aliases.find({source.moduleId, family(kind), name.text}); alias != aliases.end()) {
            if (auto origin = find([&](auto phase) { return bindings.at({alias->second, phase}); })) return std::move(*origin);
            throw fail();
        }
        const auto& package = *spaces.at(source.moduleId).package;
        auto directory = source.path.parent_path().lexically_relative(package.root / "src");
        auto local = [&](const fs::path& scope) { return find([&](auto phase) { return definition(package, scope, source, name, phase, false); }); };
        if (!directory.empty() && directory != "." && *directory.begin() != "..")
            if (auto origin = local(directory)) return std::move(*origin);
        if (auto origin = local({})) return std::move(*origin);
        auto bundled = sdkRoot() / "share/lyra/std/meta" / macroDirectory(kind) / (name.text + ".ly");
        if (!present(bundled)) {
            if (kind == MacroKind::Decorator && name.text == "derive")
                throw at(source, name.span, "LYM0001", "derive 是声明宏；请写 #derive(Json)");
            throw fail();
        }
        return {std::move(bundled), package.id, name.text, false, true};
    }
};

std::vector<std::size_t> retainLinkedDeclarations(Module& syntax, const SymbolDependencies& dependencies,
    std::vector<std::string> work, std::span<const Source> sources, std::size_t preludeFiles = 0) {
    // SDK attachments on builtins have no nominal declaration for a type reference to retain.
    for (const auto& attachment : syntax.attachments)
        if (isSdkBuiltinAttachment(sources[attachment.file], attachment.name))
            work.push_back(attachment.name.text);
    std::set<std::string> kept;
    for (std::size_t index = 0; index < work.size(); ++index) {
        const auto& name = work[index];
        if (kept.insert(name).second) if (auto found = dependencies.find(name); found != dependencies.end())
            work.insert(work.end(), found->second.begin(), found->second.end());
    }
    auto remove = [&](auto& declarations) { std::erase_if(declarations, [&](const auto& item) { return !kept.contains(item.name.text); }); };
    remove(syntax.aggregates); remove(syntax.enums); remove(syntax.aliases); remove(syntax.traits); remove(syntax.exceptions); remove(syntax.extensions); remove(syntax.attachments);
    std::vector<std::size_t> relocated(syntax.functions.size());
    std::vector<Function> functions;
    for (std::size_t index = 0; index < syntax.functions.size(); ++index) {
        auto& fn = syntax.functions[index];
        if (fn.file < preludeFiles || kept.contains(declarationGroup(fn))) {
            relocated[index] = functions.size();
            functions.push_back(std::move(fn));
        }
    }
    syntax.functions = std::move(functions);
    for (auto& item : syntax.aggregates) for (auto& field : item.fields) if (field.defaultValue)
        field.defaultValue->function = relocated[field.defaultValue->function];
    for (auto& extension : syntax.extensions) for (auto& property : extension.properties) property.getter = relocated[property.getter];
    for (auto& groups : syntax.importedExtensions) std::erase_if(groups, [&](const auto& name) { return !kept.contains(name); });
    syntax.expansions.clear();
    return relocated;
}

void keepMacroDependencies(Module& syntax, const SymbolDependencies& dependencies, std::span<const Source> sources) {
    std::vector<std::string> work;
    for (const auto& [name, needs] : dependencies)
        if (name.starts_with("$macroImplementation::") || name.starts_with("$macroPrelude::")) work.push_back(name);
    retainLinkedDeclarations(syntax, dependencies, std::move(work), sources, 2);
}

struct MacroDependencies {
    const std::vector<Source>& sources;
    const std::vector<std::shared_ptr<const Module>>& files;
    const std::map<std::string, Space>& spaces;
    const std::map<std::string, const ResolvedPackage*>& packages;
    const std::map<std::string, std::string>& prefixes;
    const SourceOverlay* overlays;
    const PackageGraph& graph;

    std::string link(const MacroOrigin& origin, Module& syntax, std::vector<Source>& code) const {
        auto package = packages.at(origin.package);
        std::map<std::string, Space> scopes{{"$macroPrelude", {package}}, {"$macroImplementation", {package}}};
        auto names = prefixes;
        std::map<std::string, ResolvedPackage> bundled;
        std::set<std::string> read;
        auto append = [&](const Source& source, const Module& parsed) {
            code.push_back(source);
            appendFileSyntax(syntax, parsed, code.size() - 1);
        };
        auto appendModule = [&](const std::string& module) {
            scopes.emplace(module, Space{spaces.at(module).package});
            for (std::size_t file = 0; file < sources.size(); ++file)
                if (sources[file].moduleId == module) append(sources[file], *files[file]);
        };
        read.insert(coreModule);
        appendModule(coreModule);
        for (std::size_t index = 0; index < syntax.imports.size(); ++index) {
            const auto use = syntax.imports[index];
            if (use.kind != ImportKind::Runtime) continue;
            const auto& source = code[use.file];
            const auto& from = *scopes.at(source.moduleId).package;
            if (use.path.size() >= 2 && use.path.front().text == "std") {
                auto name = use.path[1].text;
                auto key = "$std/" + name;
                if (!read.contains(key) && std::ranges::none_of(sources, [&](const Source& authored) { return authored.moduleId == key; })) {
                    auto root = sdkRoot() / "share/lyra/std" / name;
                    if (fs::is_directory(root / "src")) {
                        auto& stdPackage = bundled.emplace(key, ResolvedPackage{key, name, "builtin", root, {}, true}).first->second;
                        names.emplace(key, key);
                        scopes.emplace(key, Space{&stdPackage});
                        read.insert(key);
                        for (auto input : loadSources(root)) {
                            input.moduleId = key;
                            if (overlays && overlays->contains(input.path)) input = loadSource(input.path, key, overlays);
                            std::vector<ExpressionExpansion> calls;
                            auto parsed = parseConfiguredFile(input, 0, graph.configurationFor(stdPackage), &calls);
                            append(input, parsed);
                        }
                    }
                }
            }
            std::optional<ImportTarget> target;
            try { target = importTarget(code[use.file], from, use.path, names); }
            catch (const Diagnostic&) { if (use.file == 1) throw; }
            if (!target || !read.insert(target->module).second) continue;
            if (spaces.contains(target->module)) appendModule(target->module);
        }
        llvm::SHA256 hash;
        auto text = [&](std::string_view value) { hash.update(std::to_string(value.size()) + ':'); hash.update(value); };
        for (const auto& [name, space] : scopes) {
            text(name); text(space.package->id);
            for (const auto& [alias, target] : space.package->dependencies) { text(alias); text(target); }
        }
        for (std::size_t file = 2; file < code.size(); ++file) {
            text(code[file].moduleId); text(pathText(code[file].path)); text(code[file].text);
        }
        std::vector<NameReference> references;
        SymbolDependencies dependencies;
        Linker{code, scopes, names, "$macroImplementation", references, false, true}.rewrite(syntax, &dependencies);
        keepMacroDependencies(syntax, dependencies, code);
        for (const auto& function : syntax.functions) for (const auto& expr : function.expressions) {
            if (auto embed = std::get_if<EmbedExpression>(&expr.node); embed && embed->data) {
                text(*embed->data->bytes);
                if (embed->data->directory) text(*embed->data->directory);
            }
        }
        auto digest = hash.final();
        return {reinterpret_cast<const char*>(digest.data()), digest.size()};
    }
};

}

std::vector<EditorDeclaration> editorDeclarations(const Module& syntax, std::span<const Source> sources, bool generatedOnly) {
    std::vector<EditorDeclaration> result;
    auto add = [&](const auto& item, EditorKind kind, std::string detail = {}, std::string documentation = {}) {
        const auto& source = sources[item.file];
        if (generatedOnly && !source.origin) return;
        auto separator = item.name.text.rfind("::");
        auto name = item.name.text.substr(separator == std::string::npos ? 0 : separator + 2);
        if (name == "_" || name.contains('$') || item.name.span.begin == item.name.span.end) return;
        auto label = editorSpelling(source, item.name);
        if (source.origin && label.starts_with('`')) {
            constexpr std::array<std::string_view, 8> contextual{"None", "Self", "blocking", "parallel", "quote", "select", "taskGroup", "unsafe"};
            if (std::ranges::find(contextual, name) == contextual.end()) label = editorIdentifier(name);
        }
        if (documentation.empty()) documentation = documentationText(source, item.name.documentation);
        result.push_back({item.file, std::move(name), {std::move(label), kind, item.name.span, std::move(detail), std::move(documentation)}, item.isPublic});
    };
    for (const auto& record : syntax.aggregates) add(record, record.reference ? EditorKind::Class : EditorKind::Struct);
    for (const auto& item : syntax.enums) add(item, EditorKind::Enum);
    for (const auto& trait : syntax.traits) add(trait, EditorKind::Trait);
    for (const auto& alias : syntax.aliases) add(alias, EditorKind::TypeAlias, "type " + editorSpelling(sources[alias.file], alias.name) + " = " + editorSpelling(sources[alias.file], alias.target));
    for (const auto& exception : syntax.exceptions) add(exception, EditorKind::Class, "exception " + editorSpelling(sources[exception.file], exception.name));
    for (const auto& group : syntax.extensions) add(group, EditorKind::Extension, "extension " + editorSpelling(sources[group.file], group.name) + " for " + editorSpelling(sources[group.file], group.receiver));
    for (const auto& function : syntax.functions) {
        if (function.owner || function.extensionGroup || function.conversion || (generatedOnly && !sources[function.file].origin)) continue;
        const auto& source = sources[function.file];
        if (function.constant == ConstKind::Value)
            add(function, EditorKind::Constant, "const " + editorSpelling(source, function.name) + ": " + editorSpelling(source, function.result));
        else if (!function.name.text.contains('$')) {
            auto signature = describeFunction(source, function, editorSpelling(source, function.name));
            add(function, EditorKind::Function, std::move(signature.label), std::move(signature.documentation));
        }
    }
    return result;
}

namespace {

EditorFileSyntax& indexedFile(const Source& source, EditorParseCache& cache) {
    auto entry = cache.files.find(source.path);
    if (entry != cache.files.end() && entry->second.text == source.text) return entry->second;
    EditorFileSyntax file{source.text, {}, {}};
    file.syntax = indexFileSyntax(source, &file.expressions);
    return cache.files.insert_or_assign(source.path, std::move(file)).first->second;
}

struct ModuleCatalog {
    ModuleCatalog(const PackageGraph& graph, const fs::path& path, const SourceOverlay& overlays, EditorParseCache& cache, const ResolvedPackage& entry)
        : graph(graph), path(path), overlays(overlays), cache(cache), entry(entry) {}

    const PackageGraph& graph;
    const fs::path& path;
    const SourceOverlay& overlays;
    EditorParseCache& cache;
    const ResolvedPackage& entry;
    fs::path standard = sdkRoot() / "share" / "lyra" / "std";
    EditorModuleIndex index{};
    std::map<std::string, ResolvedPackage> bundled;
    std::map<std::string, std::string> prefixes;
    std::map<std::string, const ResolvedPackage*> packages;
    std::map<std::string, Space> spaces;
    std::map<std::string, fs::path> directories;
    std::vector<Source> sources;
    std::vector<NameReference> unusedReferences;
    std::map<std::pair<std::size_t, std::size_t>, EditorSymbol> symbols;
    std::multimap<std::string, std::vector<std::string>> routes;
    std::set<std::pair<ImportKind, std::vector<std::string>>> suggestedModules;
    std::vector<Import> imports;
    std::optional<std::size_t> current;
    std::vector<Expansion> expansions;
    std::vector<ExpressionExpansion> expressions;
    Linker linker{sources, spaces, prefixes, "", unusedReferences, true};
    MacroImports macroImports{sources, spaces, packages, prefixes, &overlays, graph};
    std::map<std::tuple<std::string, MacroKind, std::string>, EditorDefinition> authoredMacros;
    std::map<std::pair<MacroKind, std::string>, EditorDefinition> builtinMacros;

    void moduleCandidate(ImportKind kind, std::vector<std::string> route) {
        auto label = editorIdentifier(route.back());
        if (!label.empty() && suggestedModules.emplace(kind, route).second)
            index.imports.push_back({kind, std::move(route), {std::move(label), EditorKind::Module}});
    }

    void addPackage(const ResolvedPackage& package, std::string prefix) {
        packages.emplace(package.id, &package);
        prefixes.emplace(package.id, std::move(prefix));
    }

    std::string addModule(const ResolvedPackage& package, fs::path relative) {
        auto module = prefixes.at(package.id);
        if (relative == ".") relative.clear();
        if (!relative.empty()) module += '/' + pathText(relative);
        spaces.try_emplace(module, Space{&package});
        directories.try_emplace(module, std::move(relative));
        return module;
    }

    void loadFile(const fs::path& filePath, std::string module) {
        try { sources.push_back(loadSource(filePath, std::move(module), &overlays)); }
        catch (const Diagnostic&) { return; }
        auto file = sources.size() - 1;
        if (filePath == path) current = file;
        const auto& source = sources.back();
        auto parsed = indexedFile(source, cache);
        try { configureSyntax(parsed.syntax, source, 0, graph.configurationFor(*spaces.at(source.moduleId).package), parsed.expressions); }
        catch (const Diagnostic&) { return; }
        if (filePath == path) {
            expansions = parsed.syntax.expansions;
            expressions = parsed.expressions;
        }
        for (auto use : parsed.syntax.imports) { use.file = file; imports.push_back(std::move(use)); }
        for (auto& declaration : editorDeclarations(parsed.syntax, std::span(&source, 1))) {
            auto kind = declaration.symbol.kind;
            auto spaceKind = kind == EditorKind::Function ? SymbolKind::Callable : kind == EditorKind::Constant ? SymbolKind::Constant
                : kind == EditorKind::Extension ? SymbolKind::Extension : SymbolKind::Type;
            Identifier name{declaration.name, declaration.symbol.name};
            try { linker.declare(file, name, declaration.visible, false, spaceKind); }
            catch (const Diagnostic&) { continue; }
            symbols.emplace(std::pair{file, name.span.begin}, std::move(declaration.symbol));
        }
    }

    void loadPackages() {
        for (const auto& package : graph.packages) addPackage(package, "pkg" + std::to_string(prefixes.size()));
        routes.emplace(entry.id, std::vector<std::string>{"self"});
        for (const auto& [alias, id] : entry.dependencies) routes.emplace(id, std::vector<std::string>{alias});
        for (const auto& [id, route] : routes)
            for (auto kind : {ImportKind::Runtime, ImportKind::Macro, ImportKind::Decorator}) moduleCandidate(kind, route);
        moduleCandidate(ImportKind::Runtime, {"std"});
        std::vector<std::string> pending{entry.id};
        if (fs::is_directory(standard)) for (const auto& item : fs::directory_iterator(standard)) {
            if (!fs::is_directory(item.path() / "src")) continue;
            auto name = pathText(item.path().filename());
            if (editorIdentifier(name).empty()) continue;
            auto id = "$std/" + name;
            auto& package = bundled.emplace(id, ResolvedPackage{id, name, "builtin", item.path(), {}, true}).first->second;
            addPackage(package, id);
            routes.emplace(id, std::vector<std::string>{"std", name});
            pending.push_back(id);
        }
        std::set<std::string> reachable;
        for (std::size_t next = 0; next < pending.size(); ++next) {
            auto id = pending[next];
            if (!reachable.insert(id).second || !packages.contains(id)) continue;
            const auto& package = *packages.at(id);
            for (const auto& [alias, target] : package.dependencies) pending.push_back(target);
            auto directory = package.root / "src";
            auto paths = sourcePaths(directory, &overlays, false, true, &package);
            addModule(package, {});
            if (id == entry.id && std::ranges::find(paths, path) == paths.end()) {
                if (isTestEntry(entry.root, path)) {
                    auto module = prefixes.at(id) + "#test";
                    spaces.emplace(module, Space{&package});
                    loadFile(path, std::move(module));
                } else paths.push_back(path);
            }
            for (const auto& filePath : paths) {
                auto relative = filePath.parent_path().lexically_relative(directory);
                if (!relative.empty() && *relative.begin() == "..") relative.clear();
                loadFile(filePath, addModule(package, relative));
            }
            if (id.starts_with("$std/")) continue;
            if (fs::is_directory(directory)) for (auto item = fs::recursive_directory_iterator(directory); item != fs::recursive_directory_iterator{}; ++item) {
                if (!item->is_directory()) continue;
                auto name = pathText(item->path().filename());
                if (item->is_symlink() || name.starts_with('.')) {
                    item.disable_recursion_pending();
                    if (!item->is_symlink() && macroSourceDirectory(item->path().filename()))
                        addModule(package, item->path().parent_path().lexically_relative(directory));
                }
            }
            for (const auto& [openPath, text] : overlays) {
                auto folder = openPath.parent_path();
                if (!macroSourceDirectory(folder.filename())) continue;
                auto relative = folder.parent_path().lexically_relative(directory);
                if (!relative.empty() && *relative.begin() != "..") addModule(package, relative);
            }
        }
    }

    void runtimeSymbols();
    void macroSymbols();
};

void ModuleCatalog::runtimeSymbols() {
    const auto& source = sources[*current];
    for (bool shared : {true, false}) for (const auto& use : imports) {
        if (use.isPublic != shared) continue;
        const auto& module = sources[use.file].moduleId;
        if (use.kind == ImportKind::Runtime) {
            if ((use.isPublic && module == source.moduleId) || use.file == *current) index.occupied.insert(use.alias.text);
            try { linker.addImport(use); }
            catch (const Diagnostic&) { continue; }
        } else macroImports.aliases.try_emplace(std::tuple{module, use.kind, use.alias.text}, &use);
    }
    auto describe = [&](const Symbol& symbol, const std::string& alias) {
        auto anchor = symbol.targets.front().anchor;
        auto description = symbols.at({anchor.file, anchor.span.begin});
        description.label = editorIdentifier(alias);
        return description;
    };
    auto listExports = [&](const std::string& module, const auto& emit) {
        const auto& space = spaces.at(module);
        auto selected = [&](const std::string& name) {
            try { if (auto symbol = linker.exported(module, name)) emit(name, *symbol); }
            catch (const Diagnostic&) { return; }
        };
        for (const auto& [name, symbol] : space.definitions) if (symbol.visible) selected(name);
        for (const auto& [name, use] : space.exports) selected(name);
    };
    const auto& own = spaces.at(source.moduleId);
    for (const auto& [name, symbol] : own.definitions) {
        index.occupied.insert(name);
        index.visible.push_back(describe(symbol, name));
    }
    auto imported = [&](const Import& use) {
        try {
            auto symbol = linker.resolve(use);
            if (symbol.kind == SymbolKind::Module) {
                auto& nameSpace = index.namespaces.emplace(use.alias.text, EditorNamespace{symbol.name, {}}).first->second;
                listExports(symbol.name, [&](const auto& name, const auto& item) { nameSpace.members.push_back(describe(item, name)); });
                auto pathSpan = Span{use.path.front().span.begin, use.path.back().span.end};
                index.visible.push_back({editorModuleAlias(use.alias.text), EditorKind::Module, use.alias.span,
                    "import " + editorSpelling(source, Identifier{"", pathSpan})});
                return;
            }
            index.visible.push_back(describe(symbol, use.alias.text));
            if (use.file != *current) return;
            for (const auto& target : symbol.targets) {
                auto anchor = target.anchor;
                auto description = symbols.at({anchor.file, anchor.span.begin});
                index.definitions.push_back({use.member->span, sources[anchor.file].path, anchor.span, description});
                if (use.alias.span != use.member->span) index.definitions.push_back({use.alias.span, sources[anchor.file].path, anchor.span, description});
            }
        } catch (const Diagnostic&) { return; }
    };
    for (const auto& [name, use] : own.exports) imported(use);
    if (auto file = linker.fileImports.find(*current); file != linker.fileImports.end()) {
        for (const auto& [name, use] : file->second) imported(use);
    }
    for (const auto& [module, space] : spaces) {
        if (!directories.contains(module)) continue;
        auto [first, last] = routes.equal_range(space.package->id);
        if (first == last) continue;
        std::string generator;
        if (space.package->id == entry.id && entry.generation) {
            try { generator = moduleGenerator(entry, directories.at(module), source, {0, 0}).value_or(""); }
            catch (const Diagnostic&) { continue; }
        }
        std::vector<std::pair<std::string, EditorSymbol>> exports;
        listExports(module, [&](const auto& name, const auto& symbol) { exports.emplace_back(name, describe(symbol, name)); });
        for (auto base = first; base != last; ++base) {
            auto route = base->second;
            bool standardLibrary = route.front() == "std";
            if (standardLibrary) moduleCandidate(ImportKind::Runtime, route);
            for (const auto& component : directories.at(module)) {
                route.push_back(pathText(component));
                if (!editorIdentifier(route.back()).empty()) {
                    moduleCandidate(ImportKind::Runtime, route);
                    if (!standardLibrary) for (auto kind : {ImportKind::Macro, ImportKind::Decorator}) moduleCandidate(kind, route);
                }
            }
            if (std::ranges::any_of(route, [](const auto& word) { return editorIdentifier(word).empty(); })) continue;
            for (const auto& [name, symbol] : exports) {
                auto qualified = route;
                qualified.push_back(name);
                index.imports.push_back({ImportKind::Runtime, std::move(qualified), symbol, false, {}, module, generator});
            }
        }
    }
}

void ModuleCatalog::macroSymbols() {
    const auto& source = sources[*current];
    auto read = [&](const fs::path& file, MacroKind kind, const Configuration& configuration) -> std::optional<std::pair<EditorDefinition, bool>> {
        auto text = overlays.find(file);
        if ((text != overlays.end() ? text->second.size() : fs::file_size(file)) > macroInputByteLimit) return {};
        try {
            auto implementation = loadSource(file, {}, &overlays);
            const auto syntax = editorConfiguredSyntax(implementation, configuration, cache);
            auto name = pathText(file.stem());
            auto declaration = std::ranges::find_if(syntax.functions, [&](const auto& fn) {
                return fn.name.text == name && !fn.owner && !fn.extensionGroup;
            });
            if (declaration == syntax.functions.end()) return {};
            auto spelling = editorIdentifier(name);
            auto sigil = kind == MacroKind::Decorator ? '@' : '#';
            auto description = EditorSymbol{spelling, kind == MacroKind::Decorator ? EditorKind::Decorator : EditorKind::Macro,
                declaration->name.span, sigil + spelling, documentationText(implementation, declaration->name.documentation)};
            return std::pair{EditorDefinition{{}, file, declaration->name.span, std::move(description)}, declaration->isPublic};
        } catch (const Diagnostic&) { return {}; }
    };
    auto scan = [&](const fs::path& folder, const auto& accept) {
        auto paths = sourcePaths(folder, &overlays, false, false);
        for (const auto& file : paths) if (!editorIdentifier(pathText(file.stem())).empty()) accept(file);
    };
    for (auto kind : macroKinds) {
        auto directory = std::string(macroDirectory(kind));
        scan(standard / "meta" / directory, [&](const auto& file) {
            if (auto definition = read(file, kind, graph.configuration)) builtinMacros.emplace(std::pair{kind, pathText(file.stem())}, std::move(definition->first));
        });
        for (const auto& [module, relative] : directories) {
            const auto& package = *spaces.at(module).package;
            if (package.id.starts_with("$std/")) continue;
            scan(package.root / "src" / relative / ('.' + directory), [&](const auto& file) {
                auto pathInPackage = fs::weakly_canonical(file).lexically_relative(package.root);
                if (pathInPackage.empty() || *pathInPackage.begin() == "..") return;
                if (inactiveGeneratedPath(package.generation.get(), pathText(pathInPackage))) return;
                if (auto definition = read(file, kind, graph.configurationFor(package))) {
                    macroImports.exports[file] = definition->second;
                    authoredMacros.emplace(std::tuple{module, kind, pathText(file.stem())}, std::move(definition->first));
                }
            });
        }
    }
    auto resolveImport = [&](const Import& use, MacroKind kind) -> std::optional<EditorDefinition> {
        std::set<const Import*> active;
        try {
            if (auto origin = macroImports.resolve(use, kind, active)) {
                auto configuration = origin->bundled ? graph.configuration : graph.configurationFor(*packages.at(origin->package));
                if (auto definition = read(origin->path, kind, configuration)) return std::move(definition->first);
            }
        } catch (const Diagnostic&) {}
        return {};
    };
    auto family = MacroImports::family;
    std::map<std::pair<MacroKind, std::string>, EditorDefinition> visible;
    auto rootModule = prefixes.at(spaces.at(source.moduleId).package->id);
    for (const auto& [key, definition] : builtinMacros) visible.emplace(key, definition);
    for (const auto& module : {rootModule, source.moduleId}) for (const auto& [key, definition] : authoredMacros) {
        const auto& [owner, kind, name] = key;
        if (owner == module) visible.insert_or_assign({macroUseKind(kind), name}, definition);
    }
    for (const auto& [key, use] : macroImports.aliases) {
        const auto& [module, kind, alias] = key;
        for (auto macro : macroKinds) {
            if (family(macro) != kind) continue;
            auto resolved = resolveImport(*use, macro);
            if (module == source.moduleId) {
                if (macro != MacroKind::TypedDeclaration) visible.erase({macro, alias});
                if (resolved) visible.insert_or_assign({macroUseKind(macro), alias}, *resolved);
            }
            if (resolved && use->file == *current) {
                resolved->use = use->member->span;
                index.definitions.push_back(*resolved);
                if (use->alias.span != resolved->use) { resolved->use = use->alias.span; index.definitions.push_back(*resolved); }
            }
        }
    }
    for (const auto& [key, definition] : visible) {
        auto symbol = definition.symbol;
        symbol.label = editorIdentifier(key.second);
        index.macros.push_back({key.first, std::move(symbol)});
    }
    auto link = [&](const Identifier& name, MacroKind kind) {
        if (auto target = visible.find({kind, name.text}); target != visible.end()) {
            auto definition = target->second;
            definition.use = name.span;
            index.definitions.push_back(std::move(definition));
        }
    };
    for (const auto& expansion : expansions) link(expansion.name, expansion.decorator ? MacroKind::Decorator : MacroKind::Declaration);
    for (const auto& expression : expressions) link(expression.name, MacroKind::Expression);
    auto exported = [&](const std::string& module, MacroKind phase, const std::string& name, const EditorDefinition& definition) {
        auto kind = macroUseKind(phase);
        const auto& space = spaces.at(module);
        auto [first, last] = routes.equal_range(space.package->id);
        for (auto base = first; base != last; ++base) {
            if (base->second.front() == "std") continue;
            auto route = base->second;
            for (const auto& component : directories.at(module)) route.push_back(pathText(component));
            route.push_back(name);
            if (std::ranges::any_of(route, [](const auto& word) { return editorIdentifier(word).empty(); })) continue;
            auto description = definition.symbol;
            description.label = editorIdentifier(name);
            bool automatic = !visible.contains({kind, name}) && !macroImports.aliases.contains({source.moduleId, family(kind), name}) &&
                std::ranges::none_of(visible, [&](const auto& item) { return item.first.first == kind && item.second.path == definition.path; });
            index.imports.push_back({family(kind), std::move(route), std::move(description), automatic, kind});
        }
    };
    for (const auto& [key, definition] : authoredMacros) {
        const auto& [module, kind, name] = key;
        if (!macroImports.exports.at(definition.path) || macroImports.aliases.contains({module, family(kind), name})) continue;
        exported(module, kind, name, definition);
    }
    for (const auto& [key, use] : macroImports.aliases) if (use->isPublic) {
        const auto& [module, kind, alias] = key;
        for (auto macro : macroKinds) if (family(macro) == kind)
            if (auto definition = resolveImport(*use, macro)) exported(module, macro, alias, *definition);
    }
}

}

EditorModuleIndex indexModule(const PackageGraph& graph, const fs::path& path, const SourceOverlay& overlays, EditorParseCache& cache) {
    if (cache.files.size() >= 4096) cache.files.clear();
    auto entry = std::ranges::find(graph.packages, graph.entry, &ResolvedPackage::id);
    if (entry == graph.packages.end()) return {};
    ModuleCatalog catalog{graph, path, overlays, cache, *entry};
    catalog.loadPackages();
    if (catalog.current) { catalog.runtimeSymbols(); catalog.macroSymbols(); }
    return std::move(catalog.index);
}

const Module& editorFileSyntax(const Source& source, EditorParseCache& cache) {
    if (cache.files.size() >= 4096) cache.files.clear();
    return indexedFile(source, cache).syntax;
}

Module editorConfiguredSyntax(const Source& source, const Configuration& configuration, EditorParseCache& cache) {
    if (cache.files.size() >= 4096) cache.files.clear();
    auto file = indexedFile(source, cache);
    configureSyntax(file.syntax, source, 0, configuration, file.expressions, macroSourceDirectory(source.path.parent_path().filename()));
    return std::move(file.syntax);
}

struct EditorProbeEnvironment {
    Compilation program;
    std::map<std::string, ResolvedPackage> packages;
    std::map<std::string, Space> spaces;
    std::map<std::string, std::string> prefixes;
    std::map<std::size_t, std::map<std::string, Import>> fileImports;
    std::string entry;
    Configuration configuration;
    std::string testPackage;
    EditorParseCache& cache;

    explicit EditorProbeEnvironment(EditorParseCache& cache) : cache(cache) {}

};

std::shared_ptr<EditorProbeEnvironment> prepareEditorProbe(const PackageGraph& graph, const std::optional<fs::path>& testFile,
    const SourceOverlay& overlays, EditorParseCache& cache) {
    auto environment = std::make_shared<EditorProbeEnvironment>(cache);
    environment->configuration = graph.configuration;
    environment->testPackage = graph.testPackage;
    environment->program = loadProgram(graph, graph.entry, testFile, &overlays, nullptr, true, nullptr, environment.get());
    return environment;
}

bool queryEditorProbe(EditorProbeEnvironment& environment, Source source, EditorProbe& probe, EditorParseCache& cache) {
    auto& program = environment.program;
    auto original = std::ranges::find(program.sources, source.path, &Source::path);
    if (original == program.sources.end() || original->previous || original->origin) return false;
    auto marker = source.text.find(probe.marker);
    auto configuration = environment.configuration;
    const auto& package = *environment.spaces.at(original->moduleId).package;
    configuration.test = package.id == environment.testPackage;
    configuration.package = &package.configuration;
    const auto parsed = editorConfiguredSyntax(source, configuration, cache);
    auto bodySpan = [](const Function& function) { return function.expressions[function.body].span; };
    auto patched = std::ranges::find_if(parsed.functions, [&](const auto& function) {
        if (function.expressions.empty()) return false;
        auto span = bodySpan(function);
        return span.begin <= marker && marker < span.end;
    });
    if (patched == parsed.functions.end()) return false;
    const auto originalFile = static_cast<std::size_t>(original - program.sources.begin());
    auto cached = std::ranges::find_if(program.syntax.functions, [&](const auto& function) {
        return function.file == originalFile && function.header == patched->header && function.name.span == patched->name.span && !function.expressions.empty();
    });
    if (cached == program.syntax.functions.end()) return false;
    const auto before = bodySpan(*cached), after = bodySpan(*patched);
    std::string_view oldText = original->text, newText = source.text;
    if (before.begin != after.begin || oldText.substr(0, before.begin) != newText.substr(0, after.begin) ||
        oldText.substr(before.end) != newText.substr(after.end)) return false;

    auto syntax = program.syntax;
    auto& query = syntax.functions[static_cast<std::size_t>(cached - program.syntax.functions.begin())];
    query = *patched;
    query.name.text = cached->name.text;
    query.file = program.sources.size();
    source.moduleId = original->moduleId;
    source.importParent = originalFile;
    auto extensions = syntax.importedExtensions[originalFile];
    syntax.importedExtensions.push_back(std::move(extensions));
    program.sources.push_back(std::move(source));
    struct PopSource { std::vector<Source>& sources; ~PopSource() { sources.pop_back(); } } pop{program.sources};
    EditorIndex editor;
    editor.probe = &probe;
    Linker linker{.sources = program.sources, .spaces = environment.spaces, .prefixes = environment.prefixes, .entry = environment.entry,
        .references = editor.references, .indexing = false, .fileImports = environment.fileImports};
    try {
        linker.rewriteFunction(query, syntax);
        check(std::move(syntax), program.sources, false, nullptr, &editor);
    } catch (const EditorProbeFinished&) {}
    catch (const Diagnostic&) {}
    return true;
}

std::string editorCatalogKey(const Source& source, EditorParseCache& cache) {
    if (cache.files.size() >= 4096) cache.files.clear();
    auto& file = indexedFile(source, cache);
    if (file.catalogKey) return *file.catalogKey;
    llvm::SHA256 hash;
    auto text = [&](std::string_view value) { hash.update(std::to_string(value.size()) + ':'); hash.update(value); };
    auto span = [&](Span value) { text(std::to_string(value.begin)); text(std::to_string(value.end)); };
    auto name = [&](const Identifier& value) { text(value.text); span(value.span); };
    for (const auto& use : file.syntax.imports) {
        text("import"); text(std::to_string(static_cast<int>(use.kind))); text(use.isPublic ? "public" : "private");
        if (use.generator) name(*use.generator);
        text(std::to_string(use.path.size()));
        for (const auto& part : use.path) name(part);
        text(use.member ? "member" : "namespace");
        if (use.member) name(*use.member);
        name(use.alias);
    }
    for (const auto& declaration : editorDeclarations(file.syntax, std::span(&source, 1))) {
        const auto& symbol = declaration.symbol;
        text("declaration"); text(declaration.name); text(declaration.visible ? "public" : "private");
        text(symbol.label); text(std::to_string(static_cast<int>(symbol.kind))); span(symbol.name);
        text(symbol.detail); text(symbol.documentation);
    }
    for (const auto& prefix : file.syntax.expansions) { text(prefix.decorator ? "decorator" : "macro"); name(prefix.name); }
    for (const auto& call : file.expressions) { text("expression"); name(call.name); }
    for (const auto& condition : file.syntax.configuration.predicates) {
        span(condition.span);
        text(std::string_view(source.text).substr(condition.span.begin, condition.span.end - condition.span.begin));
    }
    for (const auto& item : file.syntax.configuration.items) span(item.span);
    const auto digest = hash.final();
    return file.catalogKey.emplace(reinterpret_cast<const char*>(digest.data()), digest.size());
}

const char* testDirectory(TestSuite suite) {
    switch (suite) {
        case TestSuite::Tests: return "tests";
        case TestSuite::Benchmarks: return "benchmarks";
        case TestSuite::Fuzz: return "fuzz";
    }
    __builtin_unreachable();
}

bool isTestEntry(const fs::path& root, const fs::path& path) {
    if (path.extension() != ".ly") return false;
    auto parent = path.parent_path();
    return parent.parent_path() == root && std::ranges::any_of(
        std::array{TestSuite::Tests, TestSuite::Benchmarks, TestSuite::Fuzz},
        [&](TestSuite suite) { return parent.filename() == testDirectory(suite); });
}

std::vector<fs::path> testEntries(const fs::path& root, TestSuite suite) {
    return sourcePaths(root / testDirectory(suite), nullptr, true, false);
}

static bool hasTestMain(const Module& syntax) {
    return std::ranges::any_of(syntax.functions, [](const auto& fn) { return fn.name.text == "main" && !fn.owner && !fn.extensionGroup; });
}

bool activeTestEntry(const fs::path& path, const Configuration& configuration) {
    auto source = loadSource(path, {});
    if (!source.text.contains("cfg")) return true;
    std::vector<ExpressionExpansion> calls;
    auto parsed = recoverFileSyntax(source, &calls);
    auto authored = hasTestMain(parsed.syntax);
    configureSyntax(parsed.syntax, source, 0, configuration, calls);
    return !authored || hasTestMain(parsed.syntax);
}

Compilation loadLooseProgram(std::vector<Source> sources, AnalysisDiagnostics* diagnostics, ParseCache* parseCache, Configuration configuration) {
    Compilation program{std::move(sources), {}};
    program.configurationKey = configuration.key();
    for (std::size_t file = 0; file < program.sources.size(); ++file) {
        const auto& source = program.sources[file];
        if (!diagnostics) {
            appendFileSyntax(program.syntax, parseConfiguredFile(source, file, configuration), file);
            continue;
        }
        std::vector<ExpressionExpansion> calls;
        auto parsed = parseCache && !source.text.contains('#') ? cachedFileSyntax(source, *parseCache) : recoverFileSyntax(source, &calls);
        for (auto& error : parsed.errors) diagnostics->add(std::move(error));
        program.incompleteDeclaration |= parsed.incompleteDeclaration;
        try {
            configureSyntax(parsed.syntax, source, file, configuration, calls);
            if (!calls.empty()) throw at(source, calls.front().name.span, "LYM0001", "此处不能调用表达式宏 #" + calls.front().name.text);
            appendFileSyntax(program.syntax, parsed.syntax, file);
        } catch (const Diagnostic& error) {
            diagnostics->add(error);
            program.incompleteDeclaration = true;
        }
    }
    for (const auto& use : program.syntax.imports) {
        auto error = at(program.sources[use.file], use.path.front().span, "LYN0003", "使用 import 需要包清单 lyra.json");
        if (!diagnostics) throw error;
        diagnostics->add(std::move(error));
        program.incompleteDeclaration = true;
    }
    if (program.incompleteDeclaration) return program;
    auto root = standardRoot() / "core";
    ResolvedPackage package{coreModule, "core", "builtin", root, {}, true};
    std::vector<Source> sourcesCore{loadSource(root / "src/sums.ly", coreModule)};
    auto core = parseConfiguredFile(sourcesCore.front(), 0, configuration);
    std::map<std::string, Space> spaces{{coreModule, {&package}}};
    std::map<std::string, std::string> prefixes{{coreModule, coreModule}};
    std::vector<NameReference> references;
    Linker{sourcesCore, spaces, prefixes, coreModule, references, false}.rewrite(core);
    appendFileSyntax(program.syntax, core, program.sources.size());
    program.sources.push_back(std::move(sourcesCore.front()));
    return program;
}

Compilation loadStandardReference(ReferenceCatalog& reference, Configuration configuration, ParseCache* parseCache) {
    PackageGraph graph;
    graph.configuration = configuration;
    return loadProgram(graph, {}, {}, nullptr, parseCache, false, nullptr, nullptr, &reference);
}

Compilation loadProgram(const PackageGraph& graph, const std::string& entry, const std::optional<fs::path>& testFile, const SourceOverlay* overlays,
    ParseCache* parseCache, bool editorProbe, AnalysisDiagnostics* diagnostics, EditorProbeEnvironment* probe, ReferenceCatalog* reference) {
    bool allStandard = reference && entry.empty();
    std::map<std::string, const ResolvedPackage*> packages;
    std::map<std::string, std::string> prefixes;
    for (const auto& package : graph.packages) {
        prefixes.emplace(package.id, "pkg" + std::to_string(packages.size()));
        packages.emplace(package.id, &package);
    }
    std::set<std::string> reachable;
    auto todo = allStandard ? std::vector<std::string>{} : std::vector<std::string>{entry};
    while (!todo.empty()) {
        auto id = todo.back(); todo.pop_back();
        if (reachable.insert(id).second) for (const auto& [alias, target] : packages.at(id)->dependencies) todo.push_back(target);
    }
    Compilation program;
    program.configurationKey = graph.configurationKey();
    std::map<std::string, Space> spaces;
    for (const auto& id : reachable) {
        checkAnalysisCancellation();
        auto package = packages.at(id);
        auto directory = package->root / "src";
        spaces.try_emplace(prefixes.at(id), Space{package});
        for (const auto& path : sourcePaths(directory, overlays, true, true, package)) {
            auto module = directoryModule(prefixes.at(id), directory, path);
            spaces.try_emplace(module, Space{package});
            try { program.sources.push_back(loadSource(path, module, overlays)); }
            catch (const Diagnostic& error) {
                if (!diagnostics) throw;
                diagnostics->add(error);
            }
        }
    }
    auto root = allStandard ? std::string{} : prefixes.at(entry);
    std::optional<std::size_t> testSource;
    if (testFile) {
        root += "#test";
        spaces.emplace(root, Space{packages.at(entry)});
        testSource = program.sources.size();
        program.sources.push_back(loadSource(*testFile, root, overlays));
    }
    Module authored;
    std::vector<std::shared_ptr<const Module>> fileSyntax;
    std::vector<bool> expressionMacros;
    std::map<std::pair<fs::path, Span>, std::shared_ptr<const EmbedData>> embedded;
    auto bindEmbeds = [&](Module& syntax, const Source& source) {
        const auto& package = *spaces.at(source.moduleId).package;
        for (auto& fn : syntax.functions) for (auto& expr : fn.expressions) {
            auto* embed = std::get_if<EmbedExpression>(&expr.node);
            if (!embed) continue;
            try {
                auto written = source.authoredSpan(expr.span);
                if (!written) throw at(source, expr.span, "LYEM0001", "#embed 必须直接声明在 Lyra 源文件中");
                auto key = std::pair{source.path, *written};
                if (auto found = embedded.find(key); found != embedded.end()) embed->data = found->second;
                else {
                    auto tree = selectResources(package.root, package.resources.get(), source, *embed, packageResourceExclusion(package));
                    program.embeddedInputs.push_back({package.id, *embed, resourceDigest(tree)});
                    if (!package.resources) for (const auto& [path, bytes] : tree)
                        if (bytes) program.readOnlyInputs.push_back(package.root / fromUtf8(path));
                    embed->data = embedded.emplace(std::move(key), embeddedData(tree, source, *embed)).first->second;
                }
            } catch (const Diagnostic& error) {
                if (!diagnostics) throw;
                diagnostics->add(error);
                program.incompleteDeclaration = true;
            }
        }
    };
    auto select = [&](Module& syntax, const Source& source, std::size_t file, std::vector<ExpressionExpansion>& calls) {
        const auto& package = *spaces.at(source.moduleId).package;
        auto authoredTestEntry = file == testSource && hasTestMain(syntax);
        try {
            configureSyntax(syntax, source, file, graph.configurationFor(package), calls);
            if (authoredTestEntry) program.inactiveTestEntry = !hasTestMain(syntax);
        } catch (const Diagnostic& error) {
            if (!diagnostics) throw;
            diagnostics->add(error);
            program.incompleteDeclaration = true;
            syntax = {};
            calls.clear();
        }
        bindEmbeds(syntax, source);
    };
    auto parseRecovering = [&](const Source& source, std::vector<ExpressionExpansion>& calls) {
        auto parsed = parseCache && !source.previous && !source.text.contains('#')
            ? cachedFileSyntax(source, *parseCache) : recoverFileSyntax(source, &calls);
        for (auto& error : parsed.errors) diagnostics->add(std::move(error));
        program.incompleteDeclaration |= parsed.incompleteDeclaration;
        return std::move(parsed.syntax);
    };
    auto parseStrict = [&](std::size_t file) -> std::pair<std::shared_ptr<const Module>, bool> {
        const auto& source = program.sources[file];
        auto* stats = parseCache && parseCache->stats ? &*parseCache->stats : nullptr;
        auto* cache = parseCache && parseCache->authored && (!testFile || source.path != *testFile) ? &*parseCache->authored : nullptr;
        auto materialize = [&](const CachedAuthoredSyntax& parsed) -> std::pair<std::shared_ptr<const Module>, bool> {
            const bool rebase = parsed.conversionFile && *parsed.conversionFile != file;
            if (!parsed.configurationSensitive && !rebase) return {parsed.syntax, !parsed.calls.empty()};
            auto syntax = std::make_shared<Module>(*parsed.syntax);
            if (rebase) for (auto& function : syntax->functions)
                if (function.conversion) function.name.text = implicitConversionName(file, function.name.span);
            auto calls = parsed.calls;
            if (parsed.configurationSensitive) select(*syntax, source, file, calls);
            return {std::move(syntax), !calls.empty()};
        };
        if (cache) {
            auto found = cache->find(source.path);
            if (found != cache->end() && found->second.text == source.text) {
                if (stats) ++stats->reusedFiles;
                return materialize(found->second);
            }
        }
        auto syntax = std::make_shared<Module>();
        std::vector<ExpressionExpansion> calls;
        {
            if (stats) ++stats->parsedFiles;
            PhaseTimer parsing(stats ? &stats->parseMs : nullptr);
            parseFile(*syntax, source, file, &calls);
        }
        if (!cache) {
            select(*syntax, source, file, calls);
            return {std::move(syntax), !calls.empty()};
        }
        // Implicit conversion names carry the file index from the parsing context.
        auto conversionFile = std::ranges::any_of(syntax->functions, &Function::conversion) ? std::optional(file) : std::nullopt;
        bool configurationSensitive = !syntax->configuration.predicates.empty() || std::ranges::any_of(syntax->functions, [](const auto& fn) {
            return std::ranges::any_of(fn.expressions, [](const auto& expr) { return std::holds_alternative<EmbedExpression>(expr.node); });
        });
        if (!configurationSensitive) select(*syntax, source, file, calls);
        auto stored = cache->insert_or_assign(source.path,
            CachedAuthoredSyntax{source.text, std::move(syntax), conversionFile, std::move(calls), configurationSensitive});
        return materialize(stored.first->second);
    };
    auto parseAuthored = [&](std::size_t file) {
        checkAnalysisCancellation();
        const auto& source = program.sources[file];
        std::shared_ptr<const Module> syntax;
        bool hasExpressions;
        if (probe || editorProbe || diagnostics) {
            std::vector<ExpressionExpansion> calls;
            auto parsed = std::make_shared<Module>();
            if (probe) {
                const auto& indexed = indexedFile(source, probe->cache);
                *parsed = indexed.syntax;
                calls = indexed.expressions;
            } else *parsed = editorProbe ? indexFileSyntax(source, &calls) : parseRecovering(source, calls);
            select(*parsed, source, file, calls);
            hasExpressions = !calls.empty();
            syntax = std::move(parsed);
        } else std::tie(syntax, hasExpressions) = parseStrict(file);
        appendFileSyntax(authored, *syntax, file);
        fileSyntax.push_back(std::move(syntax));
        expressionMacros.push_back(hasExpressions);
    };
    for (std::size_t file = 0; file < program.sources.size(); ++file) parseAuthored(file);
    std::map<std::string, ResolvedPackage> bundled;
    auto standard = standardRoot();
    std::size_t loadedImports = 0;
    auto loadStandard = [&](const std::string& name, bool handwritten, const Import* use = nullptr) {
        auto key = "$std/" + name;
        if (bundled.contains(key)) return;
        auto packageRoot = standard / name;
        if (use && !fs::is_directory(packageRoot / "src"))
            throw at(program.sources[use->file], use->path[1].span, "LYN0003", "找不到随工具链安装的标准包：" + name);
        auto& package = bundled.emplace(key, ResolvedPackage{key, name, "builtin", packageRoot, {}, true}).first->second;
        packages.emplace(key, &package);
        prefixes.emplace(key, key);
        spaces.emplace(key, Space{&package});
        for (auto source : loadSources(packageRoot)) {
            source.moduleId = key;
            if (overlays) if (auto found = overlays->find(source.path); found != overlays->end())
                source = sourceText(source.path, found->second, key);
            program.sources.push_back(std::move(source));
            auto file = program.sources.size() - 1;
            if (handwritten) parseAuthored(file);
            else {
                const auto& input = program.sources.back();
                std::vector<ExpressionExpansion> calls;
                Module syntax;
                if (diagnostics) syntax = parseRecovering(input, calls);
                else parseFile(syntax, input, file, &calls);
                select(syntax, input, file, calls);
                if (!calls.empty()) throw at(input, calls.front().name.span, "LYM0001", "此处不能调用表达式宏 #" + calls.front().name.text);
                appendFileSyntax(program.syntax, syntax, file);
            }
        }
    };
    auto loadBundled = [&](Module& syntax, bool handwritten) {
        for (; loadedImports < syntax.imports.size(); ++loadedImports) {
            const auto& use = syntax.imports[loadedImports];
            if (use.kind != ImportKind::Runtime || use.path.size() < 2 || use.path[0].text != "std") continue;
            auto name = use.path[1].text;
            loadStandard(name, handwritten, &use);
        }
    };
    loadStandard("core", true);
    if (allStandard) {
        std::set<std::string> names;
        for (const auto& folder : fs::directory_iterator(standard))
            if (folder.is_directory() && fs::is_directory(folder.path() / "src")) names.insert(pathText(folder.path().filename()));
        for (const auto& name : names) loadStandard(name, true);
    }
    loadBundled(authored, true);
    if (diagnostics && program.incompleteDeclaration) return program;
    auto linkProgram = [&] {
        Linker linker{program.sources, spaces, prefixes, root, program.references, overlays != nullptr && !editorProbe};
        linker.documenting = reference != nullptr;
        linker.rewrite(program.syntax, nullptr, diagnostics);
        if (reference) {
            auto addModule = [&](const std::string& module, const ResolvedPackage& package) {
                auto isStandard = package.id.starts_with("$std/");
                auto name = isStandard ? "std." + package.name : package.name;
                auto suffix = module.substr(prefixes.at(package.id).size());
                std::ranges::replace(suffix, '/', '.');
                reference->modules.emplace(module, ReferenceModule{name + suffix, isStandard ? name : package.name, package.version, package.root,
                    allStandard ? isStandard : package.id == entry});
            };
            std::map<SourceAnchor, std::string> spellings;
            for (const auto& fn : program.syntax.functions) {
                if (fn.conversion) spellings.emplace(SourceAnchor{fn.file, fn.name.span}, "implicit");
                if (fn.operation && !fn.hasReceiver)
                    spellings.emplace(SourceAnchor{fn.file, fn.name.span}, "operator " + std::string(operatorSpelling(*fn.operation)));
            }
            for (const auto& [module, space] : spaces) {
                addModule(module, *space.package);
                for (const auto& [name, symbol] : space.definitions) for (const auto& target : symbol.targets) if (target.visible) {
                    auto spelling = spellings.find(target.anchor);
                    reference->exports.push_back({module, spelling != spellings.end() ? spelling->second : name, target.anchor});
                }
                for (const auto& [name, use] : space.exports) for (const auto& target : linker.resolvedImports.at(&use).targets)
                    reference->exports.push_back({module, name, target.anchor, SourceAnchor{use.file, use.alias.span}, {}, use.alias.documentation});
            }
            auto meta = standard / "meta";
            if (allStandard) reference->modules.emplace("$std/meta", ReferenceModule{"std.meta", "std.meta", "builtin", meta, true});
            std::map<fs::path, std::optional<SourceAnchor>> macroDeclarations;
            auto macroDeclaration = [&](const fs::path& path, const std::string& module, const Configuration& configuration) {
                auto [found, inserted] = macroDeclarations.try_emplace(path);
                if (!inserted) return found->second;
                if (fs::file_size(path) > macroInputByteLimit) throw Diagnostic{"LYM0002", "宏实现超过大小限制：" + pathText(path)};
                auto source = loadSource(path, module);
                std::vector<ExpressionExpansion> calls;
                auto code = parseConfiguredFile(source, 0, configuration, &calls, true);
                auto name = pathText(path.stem());
                auto fn = std::ranges::find_if(code.functions, [&](const auto& item) { return !item.owner && !item.extensionGroup && item.name.text == name; });
                if (fn == code.functions.end() || (!fn->isPublic && module != "$std/meta")) return found->second;
                fn->file = reference->macroSources.size();
                found->second = SourceAnchor{fn->file, fn->name.span};
                reference->macroSources.push_back(std::move(source));
                reference->macros.functions.push_back(std::move(*fn));
                return found->second;
            };
            auto scanMacros = [&](const fs::path& folder, const std::string& module, const ResolvedPackage* owner, auto&& found) {
                auto configuration = owner ? graph.configurationFor(*owner) : graph.configuration;
                for (auto kind : macroKinds) {
                    auto directory = folder / ((allStandard ? "" : ".") + std::string(macroDirectory(kind)));
                    for (const auto& path : sourcePaths(directory, nullptr, true, false, owner)) if (auto origin = macroDeclaration(path, module, configuration))
                        found(ReferenceExport{module, pathText(path.stem()), *origin, {}, kind});
                }
            };
            auto addMacro = [&](ReferenceExport item) { reference->exports.push_back(std::move(item)); };
            if (allStandard) scanMacros(meta, "$std/meta", nullptr, addMacro);
            else {
                const auto& package = *packages.at(entry);
                auto directory = package.root / "src";
                scanMacros(directory, root, &package, addMacro);
                if (fs::is_directory(directory)) for (auto folder = fs::recursive_directory_iterator(directory); folder != fs::recursive_directory_iterator{}; ++folder) {
                    if (!folder->is_directory()) continue;
                    if (pathText(folder->path().filename()).starts_with('.') ||
                        inactiveGeneratedPath(package.generation.get(), pathText(folder->path().lexically_relative(package.root)))) {
                        folder.disable_recursion_pending();
                        continue;
                    }
                    if (folder->is_symlink()) continue;
                    auto module = root + '/' + pathText(folder->path().lexically_relative(directory));
                    scanMacros(folder->path(), module, &package, [&](ReferenceExport item) { addModule(module, package); addMacro(std::move(item)); });
                }
            }
            MacroImports imports{program.sources, spaces, packages, prefixes, overlays, graph};
            imports.collect(program.syntax);
            for (const auto& use : program.syntax.imports) if (use.isPublic && use.kind != ImportKind::Runtime) {
                const auto& module = program.sources[use.file].moduleId;
                if (!reference->modules.at(module).selected) continue;
                for (auto kind : macroKinds) if (MacroImports::family(kind) == use.kind) {
                    auto origin = imports.bindings.at({&use, kind});
                    if (!origin) continue;
                    const auto& package = *packages.at(origin->package);
                    auto relative = origin->path.parent_path().parent_path().lexically_relative(package.root / "src");
                    auto owner = prefixes.at(package.id);
                    if (!relative.empty() && relative != ".") owner += '/' + pathText(relative);
                    addModule(owner, package);
                    if (auto anchor = macroDeclaration(origin->path, owner, graph.configurationFor(package)))
                        reference->exports.push_back({module, use.alias.text, *anchor, SourceAnchor{use.file, use.alias.span}, kind, use.alias.documentation});
                }
            }
        }
        if (probe) {
            probe->spaces = std::move(spaces);
            for (auto& [name, space] : probe->spaces) {
                auto owner = probe->packages.try_emplace(space.package->id, *space.package).first;
                space.package = &owner->second;
            }
            probe->prefixes = prefixes;
            probe->fileImports = std::move(linker.fileImports);
            probe->entry = std::move(linker.entry);
        }
    };
    auto hasExpressions = std::ranges::any_of(expressionMacros, [](bool present) { return present; });
    if (!hasExpressions && authored.expansions.empty() && std::ranges::none_of(authored.imports, [](const auto& use) { return use.kind != ImportKind::Runtime; })) {
        program.syntax = std::move(authored);
        linkProgram();
        return program;
    }
    const auto authoredSources = program.sources;
    MacroImports imports{authoredSources, spaces, packages, prefixes, overlays, graph};
    imports.collect(authored);
    MacroDependencies dependencies{authoredSources, fileSyntax, spaces, packages, prefixes, overlays, graph};
    const MacroResolver resolveMacro = [&](const auto& source, const auto& name, auto kind) { return imports.resolve(source, name, kind); };
    const MacroLinker linkMacro = [&](const auto& origin, auto& syntax, auto& sources) { return dependencies.link(origin, syntax, sources); };
    const MacroConfiguration macroConfiguration = [&](const MacroOrigin& origin) {
        return origin.bundled ? graph.configuration : graph.configurationFor(*packages.at(origin.package));
    };
    const MacroEnvironment environment{resolveMacro, linkMacro, macroConfiguration, program.configurationKey};
    std::map<std::string, MacroPackage> macroPackages;
    auto macroCache = overlays || allStandard ? fs::path{} : cacheOverride();
    if (!overlays && !allStandard) macroCache = (macroCache.empty() ? graph.workspace / ".lyra" / "cache" : macroCache) / "compiler" / "macros";
    for (const auto& [module, space] : spaces)
        macroPackages.emplace(module, MacroPackage{space.package->root, space.package->id, space.package->macroInputs, overlays, macroCache,
            graph.configurationFor(*space.package), packageResourceExclusion(*space.package)});
    program.expandedMacros = !authored.expansions.empty() || hasExpressions;
    const MacroCompileInputs macroInputs{program.readOnlyInputs, program.macroReads};
    for (std::size_t file = 0; file < program.sources.size(); ++file) {
        auto& source = program.sources[file];
        if (expressionMacros[file]) {
            expandExpressions(source, file, macroPackages.at(source.moduleId), macroInputs, environment, diagnostics && !diagnostics->errors.empty());
            Module syntax;
            std::vector<ExpressionExpansion> calls;
            if (editorProbe) syntax = indexFileSyntax(source, &calls);
            else if (diagnostics && !diagnostics->errors.empty()) syntax = parseRecovering(source, calls);
            else parseFile(syntax, source, file, &calls);
            select(syntax, source, file, calls);
            appendFileSyntax(program.syntax, syntax, file);
        } else appendFileSyntax(program.syntax, *fileSyntax[file], file);
    }
    std::vector<TypedMacroUse> typed;
    if (!program.syntax.expansions.empty()) {
        auto declarations = spaces;
        Linker linker{program.sources, declarations, prefixes, root, program.references, false};
        linker.collect(program.syntax, false);
        DeclarationTypes types(linker, program.syntax);
        expandMacros(program.syntax, program.sources, macroPackages, macroInputs,
            [&](auto file, const auto& annotation, auto parameters) { return types.resolve(file, annotation, parameters); }, types.fingerprint(), environment, typed);
        loadBundled(program.syntax, false);
    }
    if (!typed.empty()) {
        TypedExports exports;
        MacroTypeQueries queries;
        for (const auto& use : typed) {
            for (const auto& name : use.prefix.exports) exports.emplace(program.sources[use.prefix.file].moduleId, name.text);
            if (use.prefix.kind == ExpansionTarget::Function) queries.try_emplace(use.body);
        }
        if (!queries.empty()) {
            auto view = program.syntax;
            auto viewSpaces = spaces;
            SymbolDependencies dependencies;
            std::vector<NameReference> references;
            Linker{.sources = program.sources, .spaces = viewSpaces, .prefixes = prefixes, .entry = root,
                .references = references, .indexing = false, .typedExports = &exports}.rewrite(view, &dependencies, diagnostics);
            std::vector<std::string> targets;
            for (const auto& [body, query] : queries) targets.push_back(declarationGroup(view.functions[body]));
            for (const auto& function : view.functions) if (function.conversion) targets.push_back(function.name.text);
            auto relocated = retainLinkedDeclarations(view, dependencies, std::move(targets), program.sources);
            MacroTypeQueries requested;
            for (const auto& [body, query] : queries) requested.try_emplace(relocated[body]);
            checkMacroTypes(std::move(view), program.sources, requested);
            for (auto& [body, query] : queries) query = std::move(requested.at(relocated[body]));
        }
        auto declarations = spaces;
        Linker linker{program.sources, declarations, prefixes, root, program.references, false};
        linker.collect(program.syntax, false);
        DeclarationTypes types(linker, program.syntax);
        expandMacros(program.syntax, program.sources, macroPackages, macroInputs,
            [&](auto file, const auto& annotation, auto parameters) { return types.resolve(file, annotation, parameters); }, types.fingerprint(), environment, typed, &queries);
        loadBundled(program.syntax, false);
    }
    if (program.incompleteDeclaration) return program;
    linkProgram();
    return program;
}

}
