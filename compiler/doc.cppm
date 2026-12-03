module;
#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SHA256.h>

export module lyra.doc;
import lyra.check;
import lyra.configuration;
import lyra.generics;
import lyra.macros;
import lyra.modules;
import lyra.numbers;
import lyra.packages;
import lyra.platform;

export namespace lyra {
int documentReference(std::span<const std::string_view> args, std::string_view version, AnalysisDiagnostics& diagnostics);
}

namespace lyra {
namespace {
namespace fs = std::filesystem;
namespace json = llvm::json;

struct DocParameter {
    std::string name, spelling, type;
    Passing passing{};
    bool variadic{};
    std::optional<std::string> defaultValue{};
    std::string documentation{};
    std::string contractType{};
};

struct Entry {
    std::string name, spelling, kind, prefix{}, suffix{};
    std::optional<SourceAnchor> anchor{};
    std::string documentation{}, result{}, receiver{}, context{}, overload{};
    std::vector<DocParameter> parameters{};
    std::vector<std::string> typeParameters{}, throwsTypes{};
    std::vector<Entry> members{};
    std::string implementationSignature{};
    std::string contractResult{}, contractReceiver{};
    std::size_t typeArity{};
    std::set<std::string> constraints{};
    std::set<std::string> contractThrows{};
    bool asynchronous{}, compileTime{}, writable{}, traitDefault{};
};

std::string sourceTextAt(const Source& source, Span span) {
    auto text = std::string_view(source.text).substr(span.begin, span.end - span.begin);
    std::string result;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] != '\r') result += text[index];
        else if (index + 1 == text.size() || text[index + 1] != '\n') result += '\n';
    }
    return result;
}

std::string bareName(std::string_view name) {
    auto separator = name.rfind("::");
    return std::string(separator == name.npos ? name : name.substr(separator + 2));
}

Entry declared(std::string kind, std::string prefix, const Identifier& name, const Source& source, std::size_t file) {
    auto spelling = source.origin ? editorIdentifier(bareName(name.text)) : std::string{};
    if (spelling.empty()) spelling = editorSpelling(source, name);
    return {bareName(name.text), std::move(spelling), std::move(kind), std::move(prefix), {}, SourceAnchor{file, name.span},
        documentationText(source, name.documentation)};
}

std::string typeSpelling(const Source& source, const Identifier& type) {
    return type.span.begin < type.span.end ? sourceTextAt(source, type.span) : bareName(type.text);
}

std::string generics(const std::vector<std::string>& names) {
    std::string result;
    for (const auto& name : names) {
        result += result.empty() ? '<' : ',';
        if (result.back() == ',') result += ' ';
        result += name;
    }
    if (!result.empty()) result += '>';
    return result;
}

void typeParameters(Entry& entry, const Source& source, std::span<const Identifier> parameters, std::span<const Bound> bounds = {}, std::size_t start = 0) {
    entry.typeArity = parameters.size() - start;
    for (std::size_t index = start; index < parameters.size(); ++index) {
        auto parameter = editorSpelling(source, parameters[index]);
        bool first = true;
        for (const auto& bound : bounds) if (bound.parameter == index) {
            parameter += std::exchange(first, false) ? ": " : " & ";
            parameter += typeSpelling(source, bound.trait);
            if (!bound.bindings.empty()) {
                std::vector<std::string> bindings;
                for (const auto& binding : bound.bindings)
                    bindings.push_back(editorSpelling(source, binding.member) + " = " + typeSpelling(source, binding.type));
                parameter += generics(bindings);
            }
        }
        entry.typeParameters.push_back(std::move(parameter));
    }
    entry.suffix += generics(entry.typeParameters);
}

DocParameter parameter(const Source& source, const Identifier* name, const Identifier& type) {
    return {name ? name->text : "", name ? editorSpelling(source, *name) : "", typeSpelling(source, type), {}, false, {},
        name ? documentationText(source, name->documentation) : ""};
}

std::string arguments(const std::vector<DocParameter>& params) {
    std::string result = "(";
    for (const auto& param : params) {
        if (&param != &params.front()) result += ", ";
        if (param.passing != Passing::Value) result += std::string(passingName(param.passing)) + ' ';
        if (!param.spelling.empty()) result += param.spelling + ": ";
        result += param.type;
        if (param.variadic) result += "...";
        if (param.defaultValue) result += " = " + *param.defaultValue;
    }
    return result + ')';
}

void functionParameters(Entry& entry, const Source& source, std::span<const Parameter> parameters, std::span<const Expr> expressions = {}) {
    for (const auto& param : parameters) {
        auto item = parameter(source, &param.name, param.type);
        item.passing = param.passing;
        item.variadic = param.variadic;
        if (param.defaultValue) item.defaultValue = sourceTextAt(source, expressions[*param.defaultValue].span);
        entry.parameters.push_back(std::move(item));
    }
    entry.suffix += arguments(entry.parameters);
}

Entry functionEntry(const Function& fn, const Source& source, bool member, std::size_t enclosing = 0) {
    auto prefix = fn.extensionGroup ? std::string{} : std::string("pub ");
    if (fn.constant != ConstKind::None) prefix += "const ";
    if (fn.owner && !fn.hasReceiver && !fn.initializer) prefix += "static ";
    if (fn.isAsync) prefix += "async ";
    if (fn.foreignSymbol) prefix += "extern ";
    if (fn.property) prefix += "val ";
    else if (!fn.conversion && !fn.initializer && fn.constant != ConstKind::Value && (!fn.operation || member)) prefix += "fn ";
    auto kind = fn.initializer ? "constructor" : fn.conversion ? "conversion" : fn.property ? "property" :
        fn.constant == ConstKind::Value ? "constant" : !member ? "function" : fn.hasReceiver ? "method" : "staticMethod";
    auto item = declared(kind, std::move(prefix), fn.name, source, fn.file);
    item.asynchronous = fn.isAsync;
    item.compileTime = fn.constant != ConstKind::None;
    if (fn.conversion) item.name = item.spelling = "implicit";
    if (fn.initializer) item.name = item.spelling = "init";
    if (fn.operation) item.name = item.spelling = "operator " + std::string(operatorSpelling(*fn.operation));
    typeParameters(item, source, fn.typeParameters, fn.bounds, enclosing);
    if (fn.conversion) item.suffix += ' ';
    if (!fn.property && fn.constant != ConstKind::Value)
        functionParameters(item, source, std::span(fn.parameters).subspan(fn.hasReceiver), fn.expressions);
    item.result = fn.initializer ? bareName(fn.result.text) : typeSpelling(source, fn.result);
    if (!fn.initializer && !item.result.empty()) item.suffix += ": " + item.result;
    for (const auto& type : fn.throwsTypes) {
        item.suffix += item.throwsTypes.empty() ? " throws " : ", ";
        item.throwsTypes.push_back(typeSpelling(source, type));
        item.suffix += item.throwsTypes.back();
    }
    return item;
}

std::string hashShape(std::span<const std::string> shape) {
    llvm::SHA256 hash;
    for (const auto& part : shape) {
        hash.update(std::to_string(part.size()));
        hash.update(":");
        hash.update(part);
    }
    return llvm::toHex(hash.final(), true).substr(0, 24);
}

std::string qualifiedTypeName(const ReferenceCatalog& catalog, const std::string& name) {
    auto separator = name.find("::");
    return separator == name.npos ? name : catalog.modules.at(name.substr(0, separator)).name + name.substr(separator);
}

std::string overloadId(const ReferenceCatalog& catalog, const std::vector<std::string>& shape) {
    std::vector<std::string> stable{shape.front()};
    for (auto part : std::span(shape).subspan(1)) {
        auto start = part.starts_with("->") ? 2 : part.find(':') + 1;
        auto type = std::string_view(part).substr(start);
        bool variadic = type.ends_with("...");
        if (variadic) type.remove_suffix(3);
        stable.push_back(part.substr(0, start) + mapTypeNames(typeForm(type), [&](const auto& name) { return qualifiedTypeName(catalog, name); }) +
            (variadic ? "..." : ""));
    }
    return hashShape(stable);
}

struct ContractTypes {
    const ReferenceCatalog& catalog;
    std::map<std::string_view, const TypeAlias*> aliases;

    ContractTypes(const ReferenceCatalog& catalog, const Module& syntax) : catalog(catalog) {
        for (const auto& alias : syntax.aliases) aliases.emplace(alias.name.text, &alias);
    }

    std::string type(const Identifier& annotation, const Source& source, std::span<const Identifier> parameters) const {
        auto form = expandTypeAliases(annotation, source, [&](const auto& name) -> const TypeAlias* {
            auto alias = aliases.find(name);
            return alias == aliases.end() ? nullptr : alias->second;
        });
        auto order = [](auto&& self, TypeForm& form) -> void {
            for (auto& argument : form.arguments) self(self, argument);
            if (form.name.starts_with("$dyn:")) std::ranges::sort(form.arguments, {}, &TypeForm::name);
        };
        order(order, form);
        return mapTypeNames(form, [&](const auto& name) {
            auto slot = std::ranges::find(parameters, name, &Identifier::text);
            if (slot != parameters.end()) return "$" + std::to_string(slot - parameters.begin());
            if (auto number = numberType(name)) return numberName(*number);
            return qualifiedTypeName(catalog, name);
        });
    }

    void bounds(Entry& entry, const Source& source, std::span<const Identifier> params, std::span<const Bound> bounds) const {
        for (const auto& bound : bounds) {
            auto name = "$" + std::to_string(bound.parameter) + ':' + type(bound.trait, source, params);
            entry.constraints.insert(name);
            for (const auto& binding : bound.bindings)
                entry.constraints.insert(name + '.' + binding.member.text + '=' + type(binding.type, source, params));
        }
    }

    void parameters(Entry& entry, const Source& source, std::span<const Identifier> types, std::span<const Parameter> parameters) const {
        for (std::size_t index = 0; index < parameters.size(); ++index)
            entry.parameters[index].contractType = type(parameters[index].type, source, types);
    }
};

std::map<SourceAnchor, Entry> declarations(const Compilation& program, const ReferenceCatalog& catalog, const ReferenceOverloads& overloads) {
    const auto& syntax = program.syntax;
    const auto& sources = program.sources;
    ContractTypes contract(catalog, syntax);
    std::map<SourceAnchor, Entry> entries;
    std::map<std::string, std::vector<const Function*>> members;
    for (const auto& fn : syntax.functions) {
        if (fn.owner) members[fn.owner->text].push_back(&fn);
        else if (fn.extensionGroup) members[fn.extensionGroup->text].push_back(&fn);
    }
    auto store = [&](Entry entry) { entries.emplace(*entry.anchor, std::move(entry)); };
    auto callable = [&](const Function& fn, bool member, std::size_t enclosing = 0) {
        const auto& source = sources[fn.file];
        auto entry = functionEntry(fn, source, member, enclosing);
        if (entry.kind != "constant" && entry.kind != "property") entry.overload = overloadId(catalog, overloads.at(*entry.anchor));
        entry.contractResult = contract.type(fn.result, source, fn.typeParameters);
        for (const auto& type : fn.throwsTypes) entry.contractThrows.insert(contract.type(type, source, fn.typeParameters));
        if (!entry.parameters.empty()) contract.parameters(entry, source, fn.typeParameters, std::span(fn.parameters).subspan(fn.hasReceiver));
        contract.bounds(entry, source, fn.typeParameters, fn.bounds);
        return entry;
    };
    auto methods = [&](Entry& entry, const auto& item) {
        for (const auto* fn : members[item.name.text]) if (fn->isPublic) entry.members.push_back(callable(*fn, true, item.typeParameters.size()));
    };
    for (const auto& fn : syntax.functions) if (fn.isPublic && !fn.owner && !fn.extensionGroup) store(callable(fn, false));
    for (const auto& item : syntax.attachments) if (isSdkBuiltinAttachment(sources[item.file], item.name))
        for (const auto* fn : members[item.name.text])
            if (fn->isPublic && fn->file == item.file && fn->owner->span == item.name.span) store(callable(*fn, true, item.typeParameters.size()));
    for (const auto& item : syntax.aliases) if (item.isPublic) {
        const auto& source = sources[item.file];
        auto entry = declared("typeAlias", "pub type ", item.name, source, item.file);
        typeParameters(entry, source, item.typeParameters);
        entry.result = typeSpelling(source, item.target);
        entry.contractResult = contract.type(item.target, source, item.typeParameters);
        entry.suffix += " = " + entry.result;
        store(std::move(entry));
    }
    for (const auto& item : syntax.exceptions) if (item.isPublic) {
        auto entry = declared("exception", "pub exception ", item.name, sources[item.file], item.file);
        Entry constructor{entry.name, entry.spelling, "constructor", {}, "(message: String)", entry.anchor, entry.documentation, entry.name};
        constructor.parameters.push_back({"message", "message", "String"});
        entry.members.push_back(std::move(constructor));
        store(std::move(entry));
    }
    for (const auto& item : syntax.aggregates) if (item.isPublic) {
        const auto& source = sources[item.file];
        auto entry = declared(item.reference ? "class" : "struct", item.reference ? "pub class " : "pub struct ", item.name, source, item.file);
        typeParameters(entry, source, item.typeParameters, item.bounds);
        contract.bounds(entry, source, item.typeParameters, item.bounds);
        bool init = std::ranges::any_of(members[item.name.text], [](const Function* fn) { return fn->initializer; });
        bool publicConstructor = !init;
        Entry constructor{entry.name, entry.spelling, "constructor", {}, {}, entry.anchor, entry.documentation, entry.name};
        for (const auto& field : item.fields) {
            if (!field.isPublic && !field.defaultValue) publicConstructor = false;
            if (!field.isPublic) continue;
            auto arg = parameter(source, &field.name, field.type);
            arg.contractType = contract.type(field.type, source, item.typeParameters);
            if (field.defaultValue) {
                const auto& fn = syntax.functions[field.defaultValue->function];
                arg.defaultValue = sourceTextAt(sources[fn.file], fn.expressions[fn.body].span);
            }
            auto member = declared("field", field.writable ? "pub var " : "pub val ", field.name, source, item.file);
            member.result = arg.type;
            member.contractResult = arg.contractType;
            member.writable = field.writable;
            member.suffix = ": " + arg.type;
            if (arg.defaultValue) member.suffix += " = " + *arg.defaultValue;
            constructor.parameters.push_back(std::move(arg));
            entry.members.push_back(std::move(member));
        }
        if (publicConstructor) {
            constructor.suffix = arguments(constructor.parameters);
            entry.members.push_back(std::move(constructor));
        }
        for (const auto& type : item.associated) if (type.isPublic) {
            auto member = declared("associatedType", "pub type ", type.name, source, item.file);
            member.result = typeSpelling(source, type.type);
            member.contractResult = contract.type(type.type, source, item.typeParameters);
            member.suffix = " = " + member.result;
            entry.members.push_back(std::move(member));
        }
        methods(entry, item);
        store(std::move(entry));
    }
    for (const auto& item : syntax.enums) if (item.isPublic) {
        const auto& source = sources[item.file];
        auto entry = declared("enum", "pub enum ", item.name, source, item.file);
        typeParameters(entry, source, item.typeParameters, item.bounds);
        contract.bounds(entry, source, item.typeParameters, item.bounds);
        for (const auto& variant : item.cases) {
            auto member = declared("case", "", variant.name, source, item.file);
            for (const auto& field : variant.fields) {
                auto param = parameter(source, field.name ? &*field.name : nullptr, field.type);
                param.contractType = contract.type(field.type, source, item.typeParameters);
                member.parameters.push_back(std::move(param));
            }
            if (!member.parameters.empty()) member.suffix = arguments(member.parameters);
            entry.members.push_back(std::move(member));
        }
        methods(entry, item);
        store(std::move(entry));
    }
    for (const auto& item : syntax.traits) if (item.isPublic) {
        const auto& source = sources[item.file];
        auto entry = declared("trait", "pub trait ", item.name, source, item.file);
        for (const auto& type : item.associated) entry.members.push_back(declared("associatedType", "type ", type, source, item.file));
        for (const auto& method : item.methods) {
            auto member = declared(method.staticMember ? "staticMethod" : "method",
                method.staticMember ? "static fn " : method.asynchronous ? "async fn " : "fn ", method.name, source, item.file);
            if (method.operation) {
                member.name = member.spelling = "operator " + std::string(operatorSpelling(*method.operation));
                const std::string shape[] = {operatorName(*method.operation)};
                member.overload = hashShape(shape);
            }
            typeParameters(member, source, method.typeParameters, method.bounds);
            functionParameters(member, source, method.parameters);
            contract.parameters(member, source, method.typeParameters, method.parameters);
            contract.bounds(member, source, method.typeParameters, method.bounds);
            member.result = typeSpelling(source, method.result);
            member.contractResult = contract.type(method.result, source, method.typeParameters);
            member.asynchronous = method.asynchronous;
            member.traitDefault = method.defaultFunction.has_value();
            member.suffix += ": " + member.result;
            entry.members.push_back(std::move(member));
        }
        store(std::move(entry));
    }
    for (const auto& item : syntax.extensions) if (item.isPublic) {
        const auto& source = sources[item.file];
        auto entry = declared("extension", "pub extension ", item.name, source, item.file);
        typeParameters(entry, source, item.typeParameters, item.bounds);
        contract.bounds(entry, source, item.typeParameters, item.bounds);
        entry.receiver = typeSpelling(source, item.receiver);
        entry.contractReceiver = contract.type(item.receiver, source, item.typeParameters);
        entry.suffix += " for " + entry.receiver;
        methods(entry, item);
        for (auto& member : entry.members) {
            member.receiver = entry.receiver;
            member.contractReceiver = entry.contractReceiver;
        }
        store(std::move(entry));
    }
    return entries;
}

std::string entryId(std::string_view name, const Entry& entry) {
    auto result = std::string(name) + ':' + entry.kind;
    if (!entry.overload.empty()) result += ':' + entry.overload;
    return result;
}

json::Object location(const Source& source, Span span, const ReferenceModule& module) {
    auto site = source.userSite(span);
    auto file = fromUtf8(site.file).lexically_relative(module.root);
    return json::Object{{"package", module.package}, {"file", pathText(file)}, {"line", site.start.line}, {"column", site.start.column},
        {"endLine", site.end.line}, {"endColumn", site.end.column}};
}

std::string defaultShape(const std::string& expression) {
    auto input = sourceText({}, expression, {});
    std::vector<std::string> parts;
    std::size_t previous = 0;
    for (const auto& token : syntaxTokens(input)) {
        if (std::string_view(expression).substr(previous, token.span.begin - previous).find('\n') != std::string_view::npos)
            parts.emplace_back("\n");
        parts.push_back(sourceTextAt(input, token.span));
        previous = token.span.end;
    }
    return hashShape(parts);
}

struct Document {
    std::map<std::string, json::Object> modules;
    std::map<std::string, json::Object> entries;

    void add(const Entry& entry, std::string_view module, std::string_view name, std::string_view spelling,
        std::string qualified, json::Value place = nullptr, bool generated = false, std::string_view owner = {},
        std::string_view origin = {}, std::string_view docs = {}) {
        auto id = entryId(qualified, entry);
        json::Array parameters, contractParameters;
        for (const auto& param : entry.parameters) {
            std::string passing(param.passing == Passing::Value ? "value" : passingName(param.passing));
            parameters.emplace_back(json::Object{{"name", param.name}, {"type", param.type}, {"passing", passing},
                {"variadic", param.variadic}, {"default", param.defaultValue ? json::Value(*param.defaultValue) : json::Value(nullptr)}, {"documentation", param.documentation}});
            contractParameters.emplace_back(json::Object{{"name", param.name}, {"type", param.contractType.empty() ? param.type : param.contractType},
                {"passing", std::move(passing)}, {"variadic", param.variadic}, {"default", param.defaultValue ? json::Value(defaultShape(*param.defaultValue)) : json::Value(nullptr)}});
        }
        json::Object object{{"id", id}, {"module", std::string(module)}, {"name", std::string(name)}, {"qualifiedName", qualified}, {"kind", entry.kind}, {"visibility", "public"},
            {"signature", entry.prefix + std::string(spelling) + entry.suffix}, {"documentation", docs.empty() ? entry.documentation : std::string(docs)},
            {"parameters", std::move(parameters)}, {"typeParameters", json::Array(entry.typeParameters)}, {"throws", json::Array(entry.throwsTypes)},
            {"source", std::move(place)}, {"generated", generated}};
        object["contract"] = json::Object{{"parameters", std::move(contractParameters)}, {"typeArity", entry.typeArity},
            {"bounds", json::Array(entry.constraints)}, {"result", entry.contractResult.empty() ? entry.result : entry.contractResult},
            {"throws", json::Array(entry.contractThrows)},
            {"receiver", entry.contractReceiver.empty() ? entry.receiver : entry.contractReceiver}, {"async", entry.asynchronous},
            {"compileTime", entry.compileTime}, {"writable", entry.writable}, {"traitDefault", entry.traitDefault}};
        if (!entry.result.empty()) object["result"] = entry.result;
        if (!entry.receiver.empty()) object["receiver"] = entry.receiver;
        if (!entry.context.empty()) object["context"] = entry.context;
        if (!entry.implementationSignature.empty()) object["implementationSignature"] = entry.implementationSignature;
        if (!owner.empty()) object["ownerId"] = std::string(owner);
        if (!origin.empty()) object["originId"] = std::string(origin);
        if (!entries.emplace(id, std::move(object)).second) throw Diagnostic{"LYC0001", "公开 API 标识重复：" + id};
    }

    void addProgram(const Compilation& program, const ReferenceCatalog& catalog, const ReferenceOverloads& overloads, bool standard) {
        auto declared = declarations(program, catalog, overloads);
        std::map<SourceAnchor, const Function*> macros;
        for (const auto& fn : catalog.macros.functions) macros.emplace(SourceAnchor{fn.file, fn.name.span}, &fn);
        for (const auto& [key, scope] : catalog.modules) if (scope.selected)
            modules.try_emplace(scope.name, json::Object{{"name", scope.name}, {"package", scope.package}, {"version", scope.version}});
        for (const auto& binding : catalog.exports) {
            const auto& scope = catalog.modules.at(binding.module);
            if (!scope.selected) continue;
            const auto& sources = binding.macro ? catalog.macroSources : program.sources;
            const auto& source = sources[binding.origin.file];
            const auto& originScope = catalog.modules.at(source.moduleId);
            std::optional<Entry> macro;
            if (binding.macro) {
                auto& fn = *macros.at(binding.origin);
                auto kind = *binding.macro == MacroKind::Decorator ? "decorator" : *binding.macro == MacroKind::Expression ? "expressionMacro" :
                    *binding.macro == MacroKind::TypedDeclaration ? "typedMacro" : "macro";
                macro = functionEntry(fn, source, false);
                macro->kind = kind;
                auto prefix = fn.isPublic ? macro->prefix : std::string("fn ");
                macro->implementationSignature = prefix + macro->spelling + macro->suffix;
                macro->prefix = *binding.macro == MacroKind::Decorator ? "@" : "#";
                macro->suffix.clear();
                macro->parameters.clear();
                macro->result.clear();
            }
            const auto& entry = macro ? *macro : declared.at(binding.origin);
            auto qualified = scope.name + "::" + binding.name;
            auto original = originScope.name + "::" + entry.name;
            std::string aliasDocs, aliasSpelling;
            auto place = location(source, binding.origin.span, originScope);
            if (binding.alias) {
                const auto& alias = program.sources[binding.alias->file];
                place = location(alias, binding.alias->span, scope);
                aliasDocs = documentationText(alias, binding.documentation);
                aliasSpelling = sourceTextAt(alias, binding.alias->span);
            }
            add(entry, scope.name, binding.name, binding.alias ? aliasSpelling : entry.spelling, qualified, std::move(place),
                source.origin.has_value(), {}, binding.alias ? entryId(original, entry) : "", aliasDocs);
            std::map<std::string, std::set<std::string>> published;
            for (const auto& member : entry.members) {
                const auto& file = sources[member.anchor->file];
                if (!file.publicMacro.empty()) published[file.publicMacro].insert(member.name);
                bool rename = binding.alias && member.kind == "constructor" && member.name == entry.name;
                const auto& name = rename ? binding.name : member.name;
                add(member, scope.name, name, rename ? aliasSpelling : member.spelling, qualified + '.' + name,
                    location(file, member.anchor->span, originScope), file.origin.has_value(), entryId(qualified, entry),
                    binding.alias ? entryId(original + '.' + member.name, member) : "");
            }
            if (!published.empty()) {
                json::Object expansions;
                for (const auto& [name, members] : published) {
                    json::Array names;
                    for (const auto& member : members) names.emplace_back(member);
                    expansions[name] = std::move(names);
                }
                entries.at(entryId(qualified, entry))["publicExpansions"] = std::move(expansions);
            }
        }
        if (standard) for (const auto& fn : program.syntax.functions) {
            const auto& source = program.sources[fn.file];
            if (!fn.isPublic || !fn.attached || !isSdkBuiltinAttachment(source, *fn.owner)) continue;
            const auto& entry = declared.at(SourceAnchor{fn.file, fn.name.span});
            const auto& scope = catalog.modules.at(source.moduleId);
            auto owner = std::string("builtin::") + fn.owner->text;
            if (auto number = numberType(fn.owner->text)) owner = "builtin::" + numberName(*number);
            add(entry, "builtin", entry.name, entry.spelling, owner + '.' + entry.name,
                location(source, fn.name.span, scope), source.origin.has_value(), owner + ":type");
        }
    }

    void addBuiltins() {
        constexpr auto name = "builtin";
        modules.try_emplace(name, json::Object{{"name", name}, {"package", name}, {"version", "builtin"}});
        auto builtins = builtinReference();
        std::map<std::string, std::string> owners;
        for (const auto& item : builtins) if (item.owner.empty()) owners.emplace(item.name, item.kind);
        for (const auto& item : builtins) {
            auto qualified = std::string(name) + "::" + (item.owner.empty() ? item.name : item.owner + '.' + item.name);
            auto owner = item.owner.empty() ? "" : std::string(name) + "::" + item.owner + ':' + owners.at(item.owner);
            Entry entry{item.name, item.name, item.kind};
            entry.context = item.context;
            entry.result = item.result;
            entry.documentation = item.documentation;
            entry.typeParameters = item.typeParameters;
            entry.typeArity = entry.typeParameters.size();
            if (item.kind == "type" || item.kind == "enum" || item.kind == "trait" || item.kind == "exception" || item.kind == "typeAlias") {
                entry.prefix = (item.kind == "typeAlias" ? "type" : item.kind) + std::string(" ");
                entry.suffix = generics(entry.typeParameters);
                if (!entry.result.empty()) entry.suffix += " = " + entry.result;
            } else {
                for (const auto& param : item.parameters) entry.parameters.push_back({param.name, param.name, param.type, {}, false, param.defaultValue});
                if (item.kind == "function" || item.kind == "staticMethod" || item.kind == "method") entry.prefix = item.kind == "staticMethod" ? "static fn " : "fn ";
                else if (item.kind == "property") entry.prefix = "val ";
                if (item.kind != "property" && (item.kind != "case" || !entry.parameters.empty()))
                    entry.suffix = generics(entry.typeParameters) + arguments(entry.parameters);
                if (!entry.result.empty() && item.kind != "case") entry.suffix += ": " + entry.result;
                if (item.kind != "property" && item.kind != "case") {
                    std::vector<std::string> shape{std::to_string(entry.typeParameters.size())};
                    for (const auto& param : entry.parameters) shape.push_back(param.type);
                    entry.overload = hashShape(shape);
                }
            }
            add(entry, name, entry.name, entry.spelling, std::move(qualified), nullptr, false, owner);
        }
        auto source = macroPreludeSource();
        Module prelude;
        parseMacroPrelude(prelude, source);
        for (const auto& item : prelude.aggregates) if (item.isPublic) {
            auto entry = declared("type", "type ", item.name, source, item.file);
            entry.context = "macro";
            add(entry, name, entry.name, entry.spelling, std::string(name) + "::" + entry.name);
        }
        for (const auto& fn : prelude.functions) if (!fn.name.text.starts_with('$')) {
            auto entry = functionEntry(fn, source, false);
            entry.prefix = "fn ";
            entry.context = "macro";
            add(entry, name, entry.name, entry.spelling, std::string(name) + "::" + entry.name);
        }
    }

};

struct TargetVariant { json::Object details; std::vector<std::string> targets; };
struct TargetedEntry { json::Object identity; std::vector<TargetVariant> variants; };

struct Reference {
    std::map<std::string, json::Object> modules;
    std::map<std::string, TargetedEntry> entries;
    std::vector<std::string> targets;

    void add(const TargetDefinition& target, Document document) {
        targets.emplace_back(target.name);
        for (auto& [name, module] : document.modules) {
            auto [found, inserted] = modules.try_emplace(name, std::move(module));
            if (inserted) found->second["targets"] = json::Array{};
            found->second.getArray("targets")->emplace_back(target.name);
        }
        for (auto& [id, item] : document.entries) {
            auto& entry = entries[id];
            for (auto name : {"id", "module", "name", "qualifiedName", "kind", "visibility"}) {
                entry.identity.try_emplace(name, std::move(*item.get(name)));
                item.erase(name);
            }
            auto variant = std::ranges::find(entry.variants, item, &TargetVariant::details);
            if (variant == entry.variants.end()) entry.variants.push_back({std::move(item), {target.name}});
            else variant->targets.emplace_back(target.name);
        }
    }

    std::string render(std::string_view version, bool standard, json::Object settings) {
        json::Array api, scopes, missing;
        for (auto& [name, item] : modules) scopes.emplace_back(std::move(item));
        for (auto& [id, entry] : entries) {
            json::Array variants;
            auto undocumented = false;
            for (auto& variant : entry.variants) {
                undocumented |= variant.details.getString("documentation")->empty();
                variant.details["targets"] = json::Array(variant.targets);
                variants.emplace_back(std::move(variant.details));
            }
            if (undocumented) missing.emplace_back(id);
            entry.identity["variants"] = std::move(variants);
            api.emplace_back(std::move(entry.identity));
        }
        json::Object result{{"schemaVersion", 2}, {"compilerVersion", std::string(version)}, {"modules", std::move(scopes)},
            {"entries", std::move(api)}, {"missingDocumentation", std::move(missing)}, {"contractVersion", 1},
            {"targets", json::Array(targets)}, {"configuration", std::move(settings)}};
        if (standard) {
            auto keywords = syntaxKeywords();
            std::ranges::sort(keywords);
            json::Array reserved, contextual, operators;
            for (auto word : keywords) reserved.emplace_back(std::string(word));
            for (auto word : syntaxContextualKeywords()) contextual.emplace_back(std::string(word));
            for (const auto& item : syntaxOperators()) operators.emplace_back(json::Object{{"spelling", std::string(item.spelling)}, {"precedence", item.precedence},
                {"associativity", std::string(item.associativity)}, {"fixity", std::string(item.fixity)}});
            result["syntax"] = json::Object{{"keywords", std::move(reserved)}, {"contextualKeywords", std::move(contextual)}, {"operators", std::move(operators)}};
        }
        return llvm::formatv("{0:2}\n", json::Value(std::move(result))).str();
    }
};

struct ApiParameter {
    std::string name, type, passing;
    bool variadic;
    std::optional<std::string> defaultValue;
};

struct ApiEntry {
    std::string name, kind, signature, owner, result, receiver;
    std::int64_t typeArity;
    bool asynchronous, compileTime, writable, traitDefault;
    std::set<std::string> bounds, throws;
    std::vector<ApiParameter> parameters;
};

using ApiEntries = std::map<std::string, ApiEntry, std::less<>>;

struct ApiReference {
    std::map<std::string, ApiEntries> targets;
    json::Object configuration;
};

ApiReference readApi(const fs::path& path) {
    auto bytes = llvm::MemoryBuffer::getFile(pathText(path));
    if (!bytes) throw fs::filesystem_error("read API reference", path, bytes.getError());
    auto invalid = [&] { return Diagnostic{"LYC0004", "需要由当前 Lyra 生成的公开 API 参考数据：" + pathText(path)}; };
    auto decoded = json::parse((*bytes)->getBuffer());
    if (!decoded) { llvm::consumeError(decoded.takeError()); throw invalid(); }
    auto* report = decoded->getAsObject();
    if (!report || report->getInteger("schemaVersion") != 2 || report->getInteger("contractVersion") != 1) throw invalid();
    auto* entries = report->getArray("entries");
    auto* targets = report->getArray("targets");
    auto* configuration = report->getObject("configuration");
    if (!entries || !targets || targets->empty() || !configuration) throw invalid();
    auto string = [&](const json::Object& object, llvm::StringRef name) {
        if (auto field = object.getString(name)) return field->str();
        throw invalid();
    };
    auto boolean = [&](const json::Object& object, llvm::StringRef name) {
        if (auto field = object.getBoolean(name)) return *field;
        throw invalid();
    };
    auto strings = [&](const json::Object& object, llvm::StringRef name) {
        auto* list = object.getArray(name);
        if (!list) throw invalid();
        std::set<std::string> values;
        for (const auto& value : *list) {
            auto text = value.getAsString();
            if (!text || !values.insert(text->str()).second) throw invalid();
        }
        return values;
    };
    ApiReference result{{}, *configuration};
    for (const auto& target : *targets) {
        auto name = target.getAsString();
        if (!name || !findTarget(name->str()) || !result.targets.try_emplace(name->str()).second) throw invalid();
    }
    for (const auto& value : *entries) {
        auto* entry = value.getAsObject();
        auto* variants = entry ? entry->getArray("variants") : nullptr;
        if (!variants || variants->empty()) throw invalid();
        auto id = string(*entry, "id");
        if (id.empty()) throw invalid();
        for (const auto& item : *variants) {
            auto* variant = item.getAsObject();
            auto* contract = variant ? variant->getObject("contract") : nullptr;
            if (!contract) throw invalid();
            auto arity = contract->getInteger("typeArity");
            auto* parameters = contract->getArray("parameters");
            if (!arity || *arity < 0 || !parameters) throw invalid();
            ApiEntry shape{string(*entry, "qualifiedName"), string(*entry, "kind"), string(*variant, "signature"),
                variant->getString("ownerId").value_or("").str(), string(*contract, "result"), string(*contract, "receiver"), *arity,
                boolean(*contract, "async"), boolean(*contract, "compileTime"), boolean(*contract, "writable"), boolean(*contract, "traitDefault"),
                strings(*contract, "bounds"), strings(*contract, "throws"), {}};
            for (const auto& param : *parameters) {
                auto* field = param.getAsObject();
                if (!field) throw invalid();
                auto* defaultValue = field->get("default");
                if (!defaultValue) throw invalid();
                shape.parameters.push_back({string(*field, "name"), string(*field, "type"), string(*field, "passing"), boolean(*field, "variadic"),
                    defaultValue->getAsNull() ? std::nullopt : std::optional(string(*field, "default"))});
            }
            auto systems = strings(*variant, "targets");
            if (systems.empty()) throw invalid();
            for (const auto& target : systems) {
                auto found = result.targets.find(target);
                if (found == result.targets.end() || !found->second.emplace(id, shape).second) throw invalid();
            }
        }
    }
    for (const auto& [target, entries] : result.targets)
        for (const auto& [id, entry] : entries) if (!entry.owner.empty() && !entries.contains(entry.owner)) throw invalid();
    return result;
}

enum class ApiImpact { Compatible, Review, Breaking };

struct ApiChange {
    ApiImpact impact = ApiImpact::Compatible;
    json::Array reasons;

    void add(ApiImpact level, llvm::StringRef reason, std::optional<std::size_t> parameter = {}) {
        impact = std::max(impact, level);
        json::Object detail{{"code", reason.str()}};
        if (parameter) detail["parameter"] = *parameter;
        reasons.emplace_back(std::move(detail));
    }
};

ApiChange compareEntry(const ApiEntry& before, const ApiEntry& after) {
    using enum ApiImpact;
    ApiChange change;
    if (before.result != after.result) change.add(Breaking, "result-type-changed");
    if (before.receiver != after.receiver) change.add(Breaking, "receiver-type-changed");
    if (before.typeArity != after.typeArity) change.add(Breaking, "type-arity-changed");
    if (before.asynchronous != after.asynchronous) change.add(Breaking, "async-changed");
    if (before.compileTime != after.compileTime)
        change.add(after.compileTime ? Compatible : Breaking, after.compileTime ? "const-added" : "const-removed");
    if (before.writable != after.writable)
        change.add(after.writable ? Compatible : Breaking, after.writable ? "field-made-writable" : "field-made-read-only");
    if (before.traitDefault != after.traitDefault)
        change.add(after.traitDefault ? Compatible : Breaking, after.traitDefault ? "trait-default-added" : "trait-default-removed");
    if (!std::ranges::includes(before.bounds, after.bounds)) change.add(Breaking, "constraints-tightened");
    else if (before.bounds != after.bounds) change.add(Compatible, "constraints-relaxed");
    if (!std::ranges::includes(before.throws, after.throws)) change.add(Review, "throws-expanded");
    else if (before.throws != after.throws) change.add(Compatible, "throws-narrowed");
    if (before.parameters.size() != after.parameters.size()) change.add(Breaking, "parameter-count-changed");
    for (std::size_t slot = 0; slot < std::min(before.parameters.size(), after.parameters.size()); ++slot) {
        const auto& old = before.parameters[slot];
        const auto& next = after.parameters[slot];
        if (old.name != next.name) change.add(Breaking, "parameter-renamed", slot + 1);
        if (old.type != next.type || old.passing != next.passing || old.variadic != next.variadic)
            change.add(Breaking, "parameter-type-changed", slot + 1);
        if (old.defaultValue) {
            if (!next.defaultValue) change.add(Breaking, "default-removed", slot + 1);
            else if (old.defaultValue != next.defaultValue) change.add(Review, "default-value-changed", slot + 1);
        } else if (next.defaultValue) change.add(Compatible, "default-added", slot + 1);
    }
    return change;
}

void compareTarget(const ApiEntries& before, const ApiEntries& after, std::string_view target, json::Array& changes, bool& breaking) {
    using enum ApiImpact;
    std::set<std::pair<std::string, std::string>> names;
    for (const auto& [id, entry] : before) names.emplace(entry.name, entry.kind);
    auto add = [&](const auto& id, const ApiEntry* old, const ApiEntry* next, ApiChange change) {
        if (change.reasons.empty()) return;
        constexpr auto level = std::array{"compatible", "review", "breaking"};
        const auto& entry = next ? *next : *old;
        breaking |= change.impact == Breaking;
        changes.emplace_back(json::Object{{"target", std::string(target)}, {"id", id}, {"name", entry.name}, {"kind", entry.kind},
            {"impact", level[static_cast<std::size_t>(change.impact)]}, {"reasons", std::move(change.reasons)},
            {"before", old ? json::Value(old->signature) : json::Value(nullptr)}, {"after", next ? json::Value(next->signature) : json::Value(nullptr)}});
    };
    for (const auto& [id, entry] : before) {
        if (auto next = after.find(id); next != after.end()) add(id, &entry, &next->second, compareEntry(entry, next->second));
        else {
            ApiChange change;
            change.add(Breaking, "removed");
            add(id, &entry, nullptr, std::move(change));
        }
    }
    for (const auto& [id, entry] : after) if (!before.contains(id)) {
        ApiChange change;
        auto owner = before.find(entry.owner);
        if (owner != before.end() && owner->second.kind == "enum" && entry.kind == "case") change.add(Breaking, "enum-case-added");
        else if (owner != before.end() && owner->second.kind == "trait" && !entry.traitDefault) change.add(Breaking, "trait-requirement-added");
        else if (names.contains({entry.name, entry.kind})) change.add(Review, "overload-added");
        else change.add(Compatible, "added");
        add(id, nullptr, &entry, std::move(change));
    }
}

int compareApi(std::span<const std::string_view> args) {
    if (args.size() < 2 || args.size() > 3 || args[0].empty() || args[1].empty() || args[0].starts_with('-') || args[1].starts_with('-') ||
        (args.size() == 3 && args[2] != "--fail-on-breaking"))
        throw Diagnostic{"LYC0001", "用法：lyra doc --compare <旧参考数据.json> <新参考数据.json> [--fail-on-breaking]"};
    auto before = readApi(fromUtf8(args[0]));
    auto after = readApi(fromUtf8(args[1]));
    if (before.configuration != after.configuration || before.targets.size() != after.targets.size() ||
        std::ranges::any_of(before.targets, [&](const auto& item) { return !after.targets.contains(item.first); }))
        throw Diagnostic{"LYC0004", "API 比较需要相同的目标、profile 和 cfg 配置"};
    json::Array changes;
    bool breaking = false;
    for (const auto& [target, entries] : before.targets) compareTarget(entries, after.targets.at(target), target, changes, breaking);
    std::cout << llvm::formatv("{0:2}\n", json::Value(json::Object{{"schemaVersion", 2}, {"breaking", breaking}, {"changes", std::move(changes)}})).str();
    if (!std::cout) throw Diagnostic{"LYI0001", "无法写入 API 差异"};
    return breaking && args.size() == 3 ? 1 : 0;
}

void protectOutput(const fs::path& output, const fs::path& input) {
    if (!output.empty() && fs::exists(output) && fs::exists(input) && fs::equivalent(output, input))
        throw Diagnostic{"LYI0001", "文档输出不能覆盖编译输入：" + pathText(input)};
}

}

int documentReference(std::span<const std::string_view> args, std::string_view version, AnalysisDiagnostics& diagnostics) {
    if (!args.empty() && args.front() == "--compare") return compareApi(args.subspan(1));
    fs::path root, output;
    PackageOptions options;
    ConfigurationOptions configuration;
    std::set<std::string_view> targets;
    bool standard = false;
    auto usage = [] { throw Diagnostic{"LYC0001", "用法：lyra doc (<包目录> [--locked] [--offline] [--cfg <键=值>]... | --stdlib) [--target <目标>]... [--release] [-o <文件>]"}; };
    for (std::size_t index = 0; index < args.size(); ++index) {
        auto arg = args[index];
        if (arg == "--stdlib" && !standard) standard = true;
        else if (arg == "--locked" && !options.locked) options.locked = true;
        else if (arg == "--offline" && !options.offline) options.offline = true;
        else if (arg == "--target" && index + 1 < args.size()) {
            auto& target = configurationTarget(args[++index]);
            if (!targets.insert(target.name).second) throw Diagnostic{"LYC0001", "重复的文档目标：" + std::string(target.name)};
        }
        else if (arg == "--release" && !configuration.release) configuration.release = true;
        else if (arg == "--cfg" && index + 1 < args.size()) configuration.overrides.push_back(parseConfigurationOverride(args[++index]));
        else if (arg == "-o" && output.empty() && index + 1 < args.size() && !args[index + 1].empty() && !args[index + 1].starts_with('-'))
            output = fs::absolute(fromUtf8(args[++index]));
        else if (root.empty() && !arg.empty() && !arg.starts_with('-')) root = fromUtf8(arg);
        else usage();
    }
    if (standard ? (!root.empty() || options.locked || options.offline || !configuration.overrides.empty()) : root.empty()) usage();
    PackageGraph graph;
    if (!standard) {
        graph = resolvePackages(root, options);
        if (!graph.missingOutputs.empty()) throw Diagnostic{"LYK0007", "未执行构建脚本，" + graph.missingOutputs.front()};
        protectOutput(output, graph.workspace / "lyra.lock");
        for (const auto& pkg : graph.packages) protectOutput(output, pkg.root / manifestFile);
        diagnostics.warnings.insert(diagnostics.warnings.end(), graph.warnings.begin(), graph.warnings.end());
    }
    auto entries = graph.entry.empty() ? graph.members : std::vector<std::string>{graph.entry};
    Reference reference;
    json::Object settings{{"profile", configuration.release ? "release" : "debug"}};
    json::Object overrides;
    ParseCache parsed;
    parsed.authored.emplace();
    bool failed = false;
    for (const auto& target : supportedTargets) {
        if (!targets.empty() && !targets.contains(target.name)) continue;
        Document doc;
        auto collect = [&](const Compilation& program, const ReferenceCatalog& catalog) {
            for (const auto& source : program.sources) if (!source.origin) protectOutput(output, source.path);
            for (const auto& source : catalog.macroSources) protectOutput(output, source.path);
            for (const auto& input : program.readOnlyInputs) protectOutput(output, input);
            ReferenceOverloads overloads;
            auto checked = checkReference(program.syntax, program.sources, overloads);
            for (auto& warning : checked.warnings) diagnostics.warnings.push_back(std::move(warning));
            doc.addProgram(program, catalog, overloads, standard);
        };
        try {
            configuration.target = &target;
            if (standard) {
                ReferenceCatalog catalog;
                auto program = loadStandardReference(catalog, {&target, configuration.release}, &parsed);
                collect(program, catalog);
                doc.addBuiltins();
            } else {
                configurePackages(graph, configuration);
                if (overrides.empty()) for (const auto& package : graph.packages) if (!package.configuration.options.empty()) {
                    json::Object effective;
                    for (const auto& [key, option] : package.configuration.options) {
                        auto stored = package.configuration.overrides.find(key);
                        const auto& value = stored == package.configuration.overrides.end() ? option.initial : stored->second;
                        effective[key] = option.boolean() ? json::Value(value == "true") : json::Value(value);
                    }
                    overrides[package.id] = std::move(effective);
                }
                for (const auto& id : entries) {
                    selectPackageInputs(graph, id);
                    if (!graph.generationErrors.empty()) throw graph.generationErrors.front();
                    ReferenceCatalog catalog;
                    auto program = loadProgram(graph, id, {}, nullptr, &parsed, false, nullptr, nullptr, &catalog);
                    collect(program, catalog);
                }
            }
            reference.add(target, std::move(doc));
        } catch (Diagnostic& error) {
            error.message = std::string(target.name) + "：" + error.message;
            diagnostics.add(std::move(error));
            failed = true;
        }
    }
    if (failed) return 1;
    settings["cfg"] = std::move(overrides);
    auto bytes = reference.render(version, standard, std::move(settings));
    if (output.empty()) {
        std::cout << bytes;
        std::cout.flush();
        if (!std::cout) throw Diagnostic{"LYI0001", "无法写入文档输出"};
    } else {
        StagingDirectory staging(output.parent_path());
        auto temporary = staging.path / output.filename();
        std::ofstream stream(temporary, std::ios::binary);
        stream << bytes;
        stream.close();
        if (!stream) throw Diagnostic{"LYI0001", "无法写入文档输出：" + pathText(output)};
        publishExecutable(temporary, output);
    }
    return 0;
}

}
