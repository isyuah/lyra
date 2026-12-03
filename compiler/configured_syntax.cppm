module;
#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

export module lyra.configured_syntax;
import lyra.syntax;

export namespace lyra {

void configureSyntax(Module& syntax, const Source& source, std::size_t file, const Configuration& context,
    std::vector<ExpressionExpansion>& calls, bool macroImplementation = false);
Module parseConfiguredFile(const Source& source, std::size_t file, const Configuration& context,
    std::vector<ExpressionExpansion>* calls = nullptr, bool macroImplementation = false);
void appendFileSyntax(Module& target, const Module& fileSyntax, std::size_t file);
void noteInactiveDeclaration(Diagnostic& error, std::span<const Source> sources, const Module& syntax,
    std::string_view module, std::string_view name, bool publicOnly = false);
void noteMissingConfiguration(Diagnostic& error, std::span<const Source> sources, const Module& syntax);

}

namespace lyra {
namespace {

struct InactiveRange { Span span, predicate; };

struct Selection {
    const Source& source;
    const Configuration& context;
    Module& syntax;
    std::size_t file;
    std::vector<bool> values{};
    std::vector<InactiveRange> inactive{};

    bool enabled(const std::vector<PredicateId>& conditions) const {
        return std::ranges::all_of(conditions, [&](auto condition) { return values[condition]; });
    }

    void evaluate() {
        const auto& raw = syntax.configuration;
        if (raw.predicates.empty()) return;
        auto settings = context.describe();
        for (const auto& predicate : raw.predicates) {
            auto value = evaluateConfiguration(predicate, source, context);
            values.push_back(value);
            syntax.configurationRegions.push_back({{file, predicate.span}, predicate.span, value, true, settings});
        }
        auto region = [&](Span extent, PredicateId id, bool active) {
            auto predicate = raw.predicates[id].span;
            syntax.configurationRegions.push_back({{file, extent}, predicate, values[id], active, settings});
            if (!active) inactive.push_back({extent, predicate});
        };
        for (const auto& item : raw.items) for (const auto& guard : item.guards) {
            if (!enabled(guard.when)) continue;
            region(item.span, guard.predicate, values[guard.predicate]);
        }
        for (const auto& fn : syntax.functions) for (const auto& expr : fn.expressions) {
            if (!expr.configuration) continue;
            const auto& setting = raw.expressions[*expr.configuration];
            if (!setting.branch) continue;
            const auto& conditional = std::get<Conditional>(expr.node);
            auto takeFirst = values[setting.predicate];
            region(fn.expressions[conditional.yes].span, setting.predicate, takeFirst);
            if (conditional.no) region(fn.expressions[*conditional.no].span, setting.predicate, !takeFirst);
        }
        std::ranges::sort(inactive, [](const auto& a, const auto& b) {
            return a.span.begin == b.span.begin ? a.span.end > b.span.end : a.span.begin < b.span.begin;
        });
        std::size_t count = 0;
        for (const auto& range : inactive) {
            if (count && range.span.end <= inactive[count - 1].span.end) continue;
            inactive[count++] = range;
        }
        inactive.resize(count);
    }

    const InactiveRange* excluded(Span where) const {
        auto prior = std::ranges::upper_bound(inactive, where.begin, {}, [](const auto& range) { return range.span.begin; });
        if (prior == inactive.begin()) return nullptr;
        --prior;
        return where.begin < prior->span.end ? &*prior : nullptr;
    }

    bool keep(const Identifier& name, bool isPublic) {
        auto range = excluded(name.span);
        if (!range) return true;
        if (!name.text.contains('$')) syntax.inactiveDeclarations.push_back({{file, name.span}, range->predicate, name.text, isPublic});
        return false;
    }

    void marks(std::vector<Attribute>& attributes) const {
        std::erase_if(attributes, [&](const auto& item) { return !enabled(item.when); });
        std::set<std::string_view> seen;
        for (auto& item : attributes) {
            item.when.clear();
            if (!seen.insert(item.name.text).second) throw at(source, item.name.span, "LYM0003", "重复标记：" + item.name.text);
        }
    }
};

void mapChildren(Expr& expr, auto&& visit) {
    auto optional = [&](auto& child) { if (child) *child = visit(*child); };
    auto qualifier = [&](TypeQualifier& owner) { optional(owner.moduleReceiver); };
    std::visit([&]<class T>(T& node) {
        if constexpr (std::is_same_v<T, Call>) {
            optional(node.receiver);
            optional(node.function);
            if (node.typeOwner) qualifier(*node.typeOwner);
            for (auto& argument : node.arguments) argument.value = visit(argument.value);
        } else if constexpr (std::is_same_v<T, QualifiedMember>) qualifier(node.owner);
        else if constexpr (std::is_same_v<T, Index>) { node.receiver = visit(node.receiver); node.offset = visit(node.offset); }
        else if constexpr (std::is_same_v<T, Member>) node.receiver = visit(node.receiver);
        else if constexpr (std::is_same_v<T, Binary>) { node.left = visit(node.left); node.right = visit(node.right); }
        else if constexpr (std::is_same_v<T, RangeValue>) { node.start = visit(node.start); node.end = visit(node.end); }
        else if constexpr (std::is_same_v<T, ListLiteral>) { for (auto& child : node.elements) child = visit(child); }
        else if constexpr (std::is_same_v<T, TextTemplate>) { for (auto& child : node.parts) child = visit(child); }
        else if constexpr (std::is_same_v<T, Block>) { for (auto& statement : node.statements) statement.expression = visit(statement.expression); }
        else if constexpr (std::is_same_v<T, Conditional>) {
            node.condition = visit(node.condition); node.yes = visit(node.yes); optional(node.no);
        } else if constexpr (std::is_same_v<T, While>) { node.condition = visit(node.condition); node.body = visit(node.body); }
        else if constexpr (std::is_same_v<T, For>) { node.input = visit(node.input); node.body = visit(node.body); }
        else if constexpr (std::is_same_v<T, Attempt>) {
            node.body = visit(node.body);
            for (auto& arm : node.arms) { optional(arm.guard); arm.body = visit(arm.body); }
        } else if constexpr (std::is_same_v<T, Match>) {
            node.subject = visit(node.subject);
            for (auto& arm : node.arms) { optional(arm.guard); arm.value = visit(arm.value); }
        } else if constexpr (std::is_same_v<T, Select>) {
            for (auto& arm : node.arms) { arm.operation = visit(arm.operation); arm.value = visit(arm.value); }
        } else if constexpr (std::is_same_v<T, Return> || std::is_same_v<T, Raise>) optional(node.value);
        else if constexpr (std::is_same_v<T, DisplayValue> || std::is_same_v<T, TypeOperation> ||
            std::is_same_v<T, Binding> || std::is_same_v<T, PatternBinding>) node.value = visit(node.value);
        else if constexpr (std::is_same_v<T, Unary> || std::is_same_v<T, Propagate> || std::is_same_v<T, TaskOp>) node.operand = visit(node.operand);
        else if constexpr (std::is_same_v<T, Blocking> || std::is_same_v<T, UnsafeBlock> || std::is_same_v<T, AsyncBlock> ||
            std::is_same_v<T, Deferred> || std::is_same_v<T, Lambda>) node.body = visit(node.body);
    }, expr.node);
}

void configureExpressions(Function& fn, const Selection& selected) {
    if (fn.expressions.empty() || selected.values.empty()) return;
    // The parser uses local expression indices. Rebuild from the body and parameter defaults so
    // passes that iterate the arena never encounter a removed expression.
    auto raw = std::exchange(fn.expressions, {});
    constexpr auto unvisited = std::numeric_limits<ExprId>::max();
    std::vector<ExprId> relocated(raw.size(), unvisited);
    auto retain = [&](auto&& self, ExprId old) -> ExprId {
        if (relocated[old] != unvisited) return relocated[old];
        auto expr = std::move(raw[old]);
        if (auto index = std::exchange(expr.configuration, {})) {
            const auto& setting = selected.syntax.configuration.expressions[*index];
            auto value = selected.values[setting.predicate];
            if (setting.branch) {
                const auto& branches = std::get<Conditional>(expr.node);
                auto child = value ? std::optional(branches.yes) : branches.no;
                if (child) {
                    auto live = self(self, *child);
                    if (!setting.hasElse) std::get<Block>(fn.expressions[live].node).cfgWithoutElse = setting.span;
                    return relocated[old] = live;
                }
                expr.node = Block{{}, {setting.span.end, setting.span.end}, setting.span};
            } else expr.node = static_cast<bool>(value);
        }
        if (auto* block = std::get_if<Block>(&expr.node)) {
            std::erase_if(block->statements, [&](const auto& statement) { return selected.excluded(raw[statement.expression].span); });
        }
        if (auto* match = std::get_if<Match>(&expr.node)) {
            std::erase_if(match->arms, [&](const auto& arm) { return selected.excluded(arm.pattern.span); });
        }
        mapChildren(expr, [&](auto child) { return self(self, child); });
        if (auto* match = std::get_if<Match>(&expr.node); match && match->arms.empty())
            throw at(selected.source, expr.span, "LYCFG0002", "当前配置下 match 没有活跃分支");
        auto id = fn.expressions.size();
        fn.expressions.push_back(std::move(expr));
        return relocated[old] = id;
    };
    for (auto& parameter : fn.parameters) if (parameter.defaultValue) *parameter.defaultValue = retain(retain, *parameter.defaultValue);
    fn.body = retain(retain, fn.body);
}

void bindFieldDefaults(Module& module, const Aggregate& record, Function* init) {
    std::vector<Parameter> earlier;
    std::vector<Statement> assignments;
    for (const auto& member : record.fields) {
        if (member.defaultValue) {
            auto& helper = module.functions[member.defaultValue->function];
            helper.parameters = earlier;
            if (init) {
                auto site = member.name.span;
                auto append = [&](auto node) { init->expressions.push_back({site, std::move(node)}); return init->expressions.size() - 1; };
                auto receiver = append(This{});
                Call call{helper.name, {}, {}, record.typeParameters};
                for (const auto& parameter : earlier) call.arguments.push_back({{}, append(Member{receiver, parameter.name})});
                auto field = append(Member{receiver, member.name});
                auto value = append(std::move(call));
                assignments.push_back({append(Binary{Op::Set, site, field, value}), site});
            }
        }
        if (!init || member.defaultValue) earlier.push_back({member.name, member.type});
    }
    if (!assignments.empty()) {
        auto& statements = std::get<Block>(init->expressions[init->body].node).statements;
        statements.insert(statements.begin(), assignments.begin(), assignments.end());
    }
}

std::vector<std::optional<std::size_t>> filterItems(auto& items, auto&& keep) {
    std::vector<std::optional<std::size_t>> relocated(items.size());
    std::size_t start = 0;
    for (std::size_t index = 0; index < items.size(); ++index) if (keep(items[index])) {
        relocated[index] = start;
        if (start != index) items[start] = std::move(items[index]);
        ++start;
    }
    items.resize(start);
    return relocated;
}

}

void configureSyntax(Module& syntax, const Source& source, std::size_t file, const Configuration& context,
    std::vector<ExpressionExpansion>& calls, bool macroImplementation) {
    Selection selected{source, context, syntax, file};
    selected.evaluate();
    auto visible = [&](const auto& item) { return selected.keep(item.name, item.isPublic); };
    auto functions = filterItems(syntax.functions, visible);
    auto aggregates = filterItems(syntax.aggregates, visible);
    auto enums = filterItems(syntax.enums, visible);
    std::erase_if(syntax.traits, [&](const auto& item) { return !visible(item); });
    std::erase_if(syntax.extensions, [&](const auto& item) { return !visible(item); });
    std::erase_if(syntax.exceptions, [&](const auto& item) { return !visible(item); });
    std::erase_if(syntax.aliases, [&](const auto& item) { return !visible(item); });
    std::erase_if(syntax.attachments, [&](const auto& item) { return selected.excluded(item.name.span); });
    std::erase_if(syntax.imports, [&](const auto& item) { return !selected.keep(item.alias, item.isPublic); });
    std::erase_if(calls, [&](const auto& call) { return selected.excluded(call.span); });

    std::map<Span, Function*> initializers;
    for (auto& fn : syntax.functions) {
        if (fn.initializer && !initializers.emplace(fn.owner->span, &fn).second)
            throw at(source, fn.name.span, "LYP0001", "class 只能声明一个活跃的 init 构造函数");
        for (auto& parameter : fn.parameters) selected.marks(parameter.attributes);
        configureExpressions(fn, selected);
        for (const auto& expr : fn.expressions) if (std::holds_alternative<EmbedExpression>(expr.node)) {
            if (macroImplementation || !source.authoredSpan(expr.span))
                throw at(source, expr.span, "LYEM0001", "#embed 必须直接声明在 Lyra 源文件中");
        }
        if (fn.pendingExpansion && selected.excluded(*fn.pendingExpansion)) {
            fn.pendingExpansion.reset();
            auto begin = fn.name.span.begin, end = fn.expressions[fn.body].span.end;
            auto call = std::ranges::lower_bound(calls, begin, {}, [](const auto& entry) { return entry.span.begin; });
            if (call != calls.end() && call->span.end <= end) fn.pendingExpansion = call->name.span;
        }
    }
    for (auto& record : syntax.aggregates) {
        std::erase_if(record.fields, [&](const auto& item) { return !visible(item); });
        std::erase_if(record.associated, [&](const auto& item) { return !visible(item); });
        for (auto& field : record.fields) {
            selected.marks(field.attributes);
            if (field.defaultValue) {
                field.defaultValue->function = *functions[field.defaultValue->function];
                const auto& helper = syntax.functions[field.defaultValue->function];
                field.defaultValue->emptyOption = std::holds_alternative<EmptyOption>(helper.expressions[helper.body].node);
            }
        }
        auto init = initializers.find(record.name.span);
        bindFieldDefaults(syntax, record, init == initializers.end() ? nullptr : init->second);
    }
    for (auto& item : syntax.enums) {
        std::erase_if(item.cases, [&](const auto& entry) { return !selected.keep(entry.name, item.isPublic); });
        if (item.cases.empty()) throw at(source, item.name.span, "LYCFG0002", "当前配置下 enum 没有活跃分支");
    }
    for (auto& item : syntax.traits) {
        std::erase_if(item.methods, [&](const auto& method) { return !selected.keep(method.name, item.isPublic); });
        std::erase_if(item.associated, [&](const auto& member) { return !selected.keep(member, item.isPublic); });
    }
    for (auto& group : syntax.extensions) {
        std::erase_if(group.properties, [&](const auto& prop) { return !selected.keep(prop.name, group.isPublic); });
        std::set<std::string_view> names;
        for (auto& prop : group.properties) {
            prop.getter = *functions[prop.getter];
            if (!names.insert(prop.name.text).second) throw at(source, prop.name.span, "LYN0002", "扩展属性重复：" + prop.name.text);
        }
    }
    std::erase_if(syntax.expansions, [&](auto& prefix) {
        const auto& relocated = prefix.kind == ExpansionTarget::Function ? functions :
            prefix.kind == ExpansionTarget::Aggregate ? aggregates : enums;
        auto target = relocated[prefix.target];
        if (!target || !selected.enabled(prefix.when)) return true;
        prefix.when.clear();
        prefix.target = *target;
        if (prefix.decorator && prefix.kind == ExpansionTarget::Function) syntax.functions[*target].pendingExpansion = prefix.name.span;
        return false;
    });
    syntax.configuration = {};
}

Module parseConfiguredFile(const Source& source, std::size_t file, const Configuration& context,
    std::vector<ExpressionExpansion>* expansions, bool macroImplementation) {
    Module syntax;
    std::vector<ExpressionExpansion> calls;
    parseFile(syntax, source, file, &calls, macroImplementation);
    configureSyntax(syntax, source, file, context, calls, macroImplementation);
    if (expansions) for (auto& call : calls) expansions->push_back(std::move(call));
    else if (!calls.empty()) throw at(source, calls.front().name.span, "LYM0001", "此处不能调用表达式宏 #" + calls.front().name.text);
    return syntax;
}

void appendFileSyntax(Module& target, const Module& parsed, std::size_t file) {
    const auto functionOffset = target.functions.size();
    const auto aggregateOffset = target.aggregates.size();
    const auto enumOffset = target.enums.size();
    auto append = [file](auto& to, const auto& from) {
        for (auto item : from) {
            item.file = file;
            to.push_back(std::move(item));
        }
    };
    append(target.functions, parsed.functions);
    for (auto aggregate : parsed.aggregates) {
        aggregate.file = file;
        for (auto& field : aggregate.fields) if (field.defaultValue) field.defaultValue->function += functionOffset;
        target.aggregates.push_back(std::move(aggregate));
    }
    append(target.imports, parsed.imports);
    for (auto expansion : parsed.expansions) {
        expansion.file = file;
        expansion.target += expansion.kind == ExpansionTarget::Aggregate ? aggregateOffset :
            expansion.kind == ExpansionTarget::Enumeration ? enumOffset : functionOffset;
        target.expansions.push_back(std::move(expansion));
    }
    append(target.traits, parsed.traits);
    append(target.enums, parsed.enums);
    for (auto extension : parsed.extensions) {
        extension.file = file;
        for (auto& property : extension.properties) property.getter += functionOffset;
        target.extensions.push_back(std::move(extension));
    }
    append(target.exceptions, parsed.exceptions);
    append(target.aliases, parsed.aliases);
    append(target.attachments, parsed.attachments);
    for (auto region : parsed.configurationRegions) {
        region.range.file = file;
        target.configurationRegions.push_back(std::move(region));
    }
    for (auto inactive : parsed.inactiveDeclarations) {
        inactive.name.file = file;
        target.inactiveDeclarations.push_back(std::move(inactive));
    }
}

void noteInactiveDeclaration(Diagnostic& error, std::span<const Source> sources, const Module& syntax,
    std::string_view module, std::string_view name, bool publicOnly) {
    for (const auto& item : syntax.inactiveDeclarations) {
        const auto& source = sources[item.name.file];
        if (item.spelling != name || source.moduleId != module || (publicOnly && !item.isPublic)) continue;
        auto predicate = std::string_view(source.text).substr(item.predicate.begin, item.predicate.end - item.predicate.begin);
        error.notes.push_back({source.userSite(item.name.span), "该声明受 cfg 条件控制：" + std::string(predicate)});
    }
}

void noteMissingConfiguration(Diagnostic& error, std::span<const Source> sources, const Module& syntax) {
    if (!error.missingName || !error.site || syntax.inactiveDeclarations.empty()) return;
    auto file = std::ranges::find_if(sources, [&](const auto& source) {
        return source.site({0, 0}).file == error.site->file;
    });
    if (file != sources.end()) noteInactiveDeclaration(error, sources, syntax, file->moduleId, error.missingName->name);
}

}
