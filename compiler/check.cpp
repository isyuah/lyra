module;
#include <algorithm>
#include <array>
#include <charconv>
#include <compare>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <lyra/utf8.hpp>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

module lyra.check;
import lyra.configured_syntax;
import lyra.generics;
import lyra.foreign;
import lyra.conversions;
import lyra.traits;
import lyra.collections;
import lyra.patterns;
import lyra.numbers;
import lyra.initialization;
import lyra.ctfe;

namespace lyra {

std::optional<Type> hiddenType(const CheckedModule& module, Type type) {
    auto arguments = [&](std::span<const Type> types) -> std::optional<Type> {
        for (auto nested : types) if (auto hidden = hiddenType(module, nested)) return hidden;
        return {};
    };
    switch (type.kind) {
        case Type::Record: {
            const auto& record = module.aggregates[type.shape];
            return record.syntax.isPublic ? arguments(record.arguments) : std::optional(type);
        }
        case Type::Enum: {
            const auto& item = module.enums[type.shape];
            return item.syntax.isPublic ? arguments(item.arguments) : std::optional(type);
        }
        case Type::List: case Type::FrozenList: return hiddenType(module, module.listElements[type.shape]);
        case Type::Task: return hiddenType(module, module.taskResults[type.shape]);
        case Type::TaskLocal: return hiddenType(module, module.taskLocalValues[type.shape]);
        case Type::Channel: return hiddenType(module, module.channelElements[type.shape]);
        case Type::Option: return hiddenType(module, module.sumTypes[type.shape].success);
        case Type::Result: {
            const auto& sum = module.sumTypes[type.shape];
            if (auto hidden = hiddenType(module, sum.success)) return hidden;
            return hiddenType(module, sum.failure);
        }
        case Type::Dyn: {
            const auto& shape = module.dynamicTypes[type.shape];
            return module.traits[shape.trait].isPublic ? arguments(shape.bindings) : std::optional(type);
        }
        case Type::Exception: return type.id < firstDeclaredException || module.exceptions[type.id - firstDeclaredException].isPublic ? std::nullopt : std::optional(type);
        case Type::Closure: {
            const auto& shape = module.signatures[type.shape];
            if (auto hidden = arguments(shape.parameters)) return hidden;
            return hiddenType(module, shape.result);
        }
        default: return {};
    }
}

const std::optional<ConstValue>& constantValue(const CheckedModule& module, ConstantUse target) {
    static const std::optional<ConstValue> uninstantiated;
    if (target.kind == ConstantUse::Uninstantiated) return uninstantiated;
    return target.kind == ConstantUse::Block ? module.blockConstants[target.index].value : module.constants[target.index];
}

namespace {

using Names = std::unordered_map<std::string, std::size_t>;
using Overloads = std::unordered_map<std::string, std::vector<std::size_t>>;

const std::string& linkedName(const Identifier& name) { return name.linked.empty() ? name.text : name.linked; }

struct BuiltinScalar { Type type; std::string_view documentation; };
constexpr BuiltinScalar scalarTypes[] = {
    {Type::Bool, "布尔值，仅有 `true` 和 `false`。条件表达式需要布尔值，不隐式使用数字或空值判断真假。"},
    {Type::String, "不可变 UTF-8 文本，可包含 NUL。下标与 `size` 按 Unicode 标量计数，`byteSize` 按字节计数。"},
    {Type::Char, "单个 Unicode 标量，不等同于用户看到的字素；可用 `codePoint` 读取其数值。"},
    {Type::Bytes, "不可变原始字节串，不要求有效 UTF-8。下标从零开始，元素类型为 `UInt8`。"},
    {Type::Unit, "没有有用载荷的单值类型，例如没有结果的函数或空块的值。"},
    {Type::CPtr, "不透明 C 指针。调用方负责原生内存的边界、对齐、生命周期与线程同步；读写等操作要求 `unsafe`。"},
    {Type::CCallback, "为 C 调用登记的同步 Lyra 闭包。登记保活捕获环境，必须先停止原生调用再显式关闭。"},
    {Type::Any, "装箱任意具体值，保留运行时类型；用 `as? T` 做检查转换，也可以读取结构体或类的公开字段。"},
    {Type::Error, "用于 `Result` 的共同业务错误值，不是可抛出的 `Exception`；保留原始值、前因和附加失败。"},
};
struct BuiltinGeneric { std::string_view name; Type::Kind kind; std::array<std::string_view, 2> parameters; std::string_view documentation; };
constexpr BuiltinGeneric builtinGenerics[] = {
    {"List", Type::List, {"T"}, "有序可变列表，索引从零开始；普通赋值共享列表，切片创建独立的浅拷贝。"},
    {"FrozenList", Type::FrozenList, {"T"}, "列表槽位的只读浅快照，可索引和遍历；如果元素是类实例，仍共享同一个对象。"},
    {"Task", Type::Task, {"T"}, "异步工作及其结果。异步调用构造冷任务，在首次 `await` 或 `spawn` 时启动，之后共享结果。"},
    {"TaskLocal", Type::TaskLocal, {"T"}, "任务作用域值的独立键。用 `withLocal` 绑定，用 `get` 读取，相同类型的不同键互不影响。"},
    {"Channel", Type::Channel, {"T"}, "支持跨任务传值的有界通道；容量为零时直接交接，正容量提供缓冲。"},
    {"Option", Type::Option, {"T"}, "可选值：`Some(value)` 或 `None`。`T?` 是 `Option<T>` 的简写。"},
    {"Result", Type::Result, {"T", "E"}, "成功时保存 `Ok(value)`，业务失败时保存 `Err(error)`。"},
};

struct BuiltinAttachment { Type key; std::size_t arity; };

std::optional<BuiltinAttachment> builtinAttachment(const CheckedModule& module, std::string_view name) {
    if (name.contains("::")) return {};
    if (auto type = numberType(name)) return BuiltinAttachment{*type, 0};
    for (const auto& item : scalarTypes)
        if (name == typeName(module, item.type)) return BuiltinAttachment{item.type, 0};
    auto generic = std::ranges::find(builtinGenerics, name, &BuiltinGeneric::name);
    if (generic == std::end(builtinGenerics)) return {};
    return BuiltinAttachment{generic->kind, generic->parameters.back().empty() ? 1u : 2u};
}

bool builtInDisplay(Type type) { return numericType(type) || type == Type::Bool || type == Type::String || type == Type::Char; }

}

std::string typeName(const CheckedModule& module, Type type, bool canonical) {
    auto name = [&](Type nested) { return typeName(module, nested, canonical); };
    switch (type.kind) {
        case Type::Bool: return "Bool";
        case Type::Int: case Type::UInt: case Type::Real: return numberName(type);
        case Type::Unit: return "Unit";
        case Type::Never: return canonical ? "$never" : "Never";
        case Type::String: return "String";
        case Type::Char: return "Char";
        case Type::Bytes: return "Bytes";
        case Type::Exception: {
            if (type.id < firstDeclaredException) return std::string(builtinExceptionNames[type.id]);
            const auto& full = module.exceptions[type.id - firstDeclaredException].name.text;
            auto separator = full.rfind("::");
            return canonical || separator == full.npos ? full : full.substr(separator + 2);
        }
        case Type::CPtr: return "CPtr";
        case Type::ManagedHandle: return "ManagedHandle";
        case Type::CCallback: return "CCallback";
        case Type::Any: return "Any";
        case Type::Error: return "Error";
        case Type::Dyn: {
            const auto& shape = module.dynamicTypes[type.shape];
            const auto& trait = module.traits[shape.trait];
            const auto& full = trait.name.text;
            auto separator = full.rfind("::");
            auto text = canonical ? "$dyn:" + full : "dyn " + (separator == full.npos ? full : full.substr(separator + 2));
            if (shape.bindings.empty()) return text;
            std::vector<std::size_t> order;
            for (std::size_t slot = 0; slot < shape.bindings.size(); ++slot) order.push_back(slot);
            if (canonical) std::ranges::sort(order, {}, [&](auto slot) -> const auto& { return trait.associated[slot].text; });
            text += '<';
            for (auto slot : order) {
                if (slot != order.front()) text += canonical ? "," : ", ";
                const auto& member = trait.associated[slot].text;
                text += canonical ? "$bind:" + member + '<' + name(shape.bindings[slot]) + '>' : member + '=' + name(shape.bindings[slot]);
            }
            return text + '>';
        }
        case Type::Record: case Type::Enum: {
            const auto& full = type.kind == Type::Record ? module.aggregates[type.shape].syntax.name.text : module.enums[type.shape].syntax.name.text;
            const auto& arguments = type.kind == Type::Record ? module.aggregates[type.shape].arguments : module.enums[type.shape].arguments;
            auto separator = full.rfind("::");
            auto text = canonical || separator == full.npos ? full : full.substr(separator + 2);
            if (arguments.empty()) return text;
            text += '<';
            for (std::size_t index = 0; index < arguments.size(); ++index) {
                if (index) text += canonical ? "," : ", ";
                text += name(arguments[index]);
            }
            return text + '>';
        }
        case Type::Variable: return module.variableNames[type.id];
        case Type::Projection: {
            const auto& projection = module.projections[type.id];
            return canonical ? "$assoc:" + projection.member + '<' + name(projection.owner) + '>' : name(projection.owner) + '.' + projection.member;
        }
        case Type::Task: return "Task<" + name(module.taskResults[type.shape]) + ">";
        case Type::TaskLocal: return "TaskLocal<" + name(module.taskLocalValues[type.shape]) + ">";
        case Type::Channel: return "Channel<" + name(module.channelElements[type.shape]) + ">";
        case Type::List: return "List<" + name(module.listElements[type.shape]) + ">";
        case Type::FrozenList: return "FrozenList<" + name(module.listElements[type.shape]) + ">";
        case Type::IntRange: return "Range<Int>";
        case Type::Option: return "Option<" + name(module.sumTypes[type.shape].success) + ">";
        case Type::Result: return "Result<" + name(module.sumTypes[type.shape].success) + "," + name(module.sumTypes[type.shape].failure) + ">";
        case Type::Closure: {
            const auto& shape = module.signatures[type.shape];
            auto first = !canonical && shape.receiver ? 1u : 0u;
            std::string out = canonical ? (shape.receiver ? "$receiverFn<" : "$fn<") : "(";
            if (first) {
                auto receiver = shape.parameters.front();
                auto spelling = name(receiver);
                if (receiver.kind == Type::Closure) spelling = '(' + spelling + ')';
                out = spelling + ".(";
            }
            for (std::size_t slot = first; slot < shape.parameters.size(); ++slot) {
                if (slot != first) out += canonical ? "," : ", ";
                out += name(shape.parameters[slot]);
            }
            if (canonical) return out + (shape.parameters.empty() ? "" : ",") + name(shape.result) + ">";
            return out + ") -> " + name(shape.result);
        }
    }
    throw std::logic_error("invalid Lyra type");
}

std::vector<EditorSymbol> editorBuiltins(bool types, bool constraints) {
    std::vector<EditorSymbol> symbols;
    if (constraints) return {{"Eq", EditorKind::Trait}, {"Hash", EditorKind::Trait}, {"Ord", EditorKind::Trait}};
    if (types) {
        CheckedModule module;
        for (const auto& item : scalarTypes) symbols.push_back({typeName(module, item.type), EditorKind::TypeAlias});
        for (auto name : builtinExceptionNames) symbols.push_back({std::string(name), EditorKind::TypeAlias});
        for (auto kind : {Type::Int, Type::UInt, Type::Real}) for (auto width : {8u, 16u, 32u, 64u})
            if (kind != Type::Real || width >= 32) {
                auto prefix = kind == Type::Int ? "Int" : kind == Type::UInt ? "UInt" : "Float";
                symbols.push_back({prefix + std::to_string(width), EditorKind::TypeAlias});
            }
        for (auto name : {"Int", "UInt", "Float", "Never", "Range", "TaskOutcome"})
            symbols.push_back({name, EditorKind::TypeAlias});
        for (const auto& item : builtinGenerics) symbols.push_back({std::string(item.name), EditorKind::TypeAlias});
        for (auto name : {"ChannelSendResult", "ChannelReceiveResult"}) symbols.push_back({name, EditorKind::Enum});
    } else {
        symbols = {{"print", EditorKind::Function, {}, "fn print(value: Number | Bool | Char | String): Unit", "将标量值和换行写入 stdout。"},
            {"sleepMs", EditorKind::Function, {}, "fn sleepMs(milliseconds: Int): Task<Unit>"},
            {"gcCollect", EditorKind::Function, {}, "fn gcCollect(): Unit"}, {"awaitOutcome", EditorKind::Function},
            {"Some", EditorKind::EnumCase}, {"None", EditorKind::EnumCase}, {"Ok", EditorKind::EnumCase}, {"Err", EditorKind::EnumCase}};
        for (auto name : {"Channel", "TaskLocal", "FrozenList", "Error"}) symbols.push_back({name, EditorKind::Constructor});
        for (auto name : builtinExceptionNames) symbols.push_back({std::string(name), EditorKind::Constructor});
        for (auto name : {"Task", "TaskOutcome", "CPtr", "CCallback"}) symbols.push_back({name, EditorKind::Class});
        for (auto name : {"ChannelSendResult", "ChannelReceiveResult"}) symbols.push_back({name, EditorKind::Enum});
    }
    return symbols;
}

struct EditorBodyCache {
    struct Body { EditorIndex editor; std::vector<SourceAnchor> calls; };
    std::vector<std::vector<FunctionBodyRange>> frames;
    std::map<SourceAnchor, Body> bodies;
};

namespace {

struct BuiltinCallRule {
    Callee callee;
    std::string_view name, result;
    std::array<std::pair<std::string_view, std::string_view>, 3> parameters{};
    std::string_view generics{}, owner{}, context{}, documentation{};

    std::size_t arity() const {
        return static_cast<std::size_t>(std::ranges::count_if(parameters, [](const auto& param) { return !param.first.empty(); }));
    }
};

constexpr BuiltinCallRule builtinCalls[] = {
    {Callee::Print, "print", "Unit", {{{"value", "Number | Bool | Char | String"}}}, {}, {}, {}, "Writes a scalar value followed by a newline to stdout."},
    {Callee::Collect, "gcCollect", "Unit", {}, {}, {}, {}, "主动执行一次垃圾回收；不替代文件等资源的显式清理。"},
    {Callee::Sleep, "sleepMs", "Task<Unit>", {{{"milliseconds", "Int"}}}, {}, {}, {}, "创建延时冷任务，不阻塞执行线程；非正延时在启动后立即就绪。"},
    {Callee::AwaitOutcome, "awaitOutcome", "TaskOutcome<T>", {{{"task", "Task<T>"}}}, "T", {}, "async",
        "等待任务，并把目标的成功、异常与取消作为值返回；等待者自身的取消仍会中断等待。"},
    {Callee::WithLocal, "withLocal", "Task<R>", {{{"key", "TaskLocal<T>"}, {"value", "T"}, {"task", "Task<R>"}}}, "T,R", {}, {},
        "构造冷任务，在启动时建立 `key = value` 的子作用域再等待传入任务，不改写调用者的作用域值。"},
    {Callee::ChannelCreate, "Channel", "Channel<T>", {{{"capacity", "Int"}}}, "T", {}, {},
        "创建通道；容量为零时直接交接，正数为可缓冲元素数，负容量无效。"},
    {Callee::LocalKey, "TaskLocal", "TaskLocal<T>", {}, "T", {}, {}, "创建新的任务局部键；尚未绑定时查询得到 `None`。"},
    {Callee::FreezeList, "FrozenList", "FrozenList<T>", {{{"items", "List<T>"}}}, "T", {}, {},
        "取列表槽位的只读浅快照；原列表之后的增删或替换不影响快照。"},
    {Callee::BusinessError, "Error", "Error", {{{"value", "T"}, {"cause", "Error?"}}}, "T", {}, {},
        "将字符串或提供同步 `message()` 的业务错误包装成共同 `Error`，可附带前因。"},
    {Callee::BytesFromHex, "fromHex", "Option<Bytes>", {{{"text", "String"}}}, {}, "Bytes", {},
        "每两个十六进制字符解码一个字节，接受大小写，不接受前缀或空格。非法字符或奇数长度返回 `None`。"},
    {Callee::TaskCancelled, "cancelled", "Bool", {}, {}, "Task", {}, "查询当前任务是否已请求取消，不触发取消展开；没有当前任务时返回 `false`。"},
    {Callee::TaskCheckCancellation, "checkCancellation", "Unit", {}, {}, "Task", {},
        "执行一次协作式取消检查；发现取消时开始清理并跳过普通 `catch`，没有任务或屏蔽取消时不退出。"},
    {Callee::PtrAllocate, "alloc", "CPtr", {{{"bytes", "Int"}}}, {}, "CPtr", "unsafe",
        "用 C 分配器分配指定字节数的未初始化内存；负长度或分配失败会抛异常，成功后须显式释放。"},
    {Callee::PtrNull, "nullPtr", "CPtr", {}, {}, "CPtr", {}, "返回空 C 指针，不能解引用。"},
    {Callee::CallbackRegister, "register", "CCallback", {{{"callback", "(Args...) -> R"}, {"fallback", "R"}}}, "R", "CCallback", "unsafe",
        "登记同步 C 回调并保活其闭包；Lyra 异常不会穿越 C 边界，失败时向 C 返回 `fallback`，用 `takeError()` 取异常。"},
};

const BuiltinCallRule* builtinCall(std::string_view name, std::string_view owner = {}) {
    auto found = std::ranges::find_if(builtinCalls, [&](const auto& call) { return call.name == name && call.owner == owner; });
    return found == std::end(builtinCalls) ? nullptr : found;
}

void builtinEnumerations(auto&& accept) {
    auto emit = [&](std::string_view name, std::string_view docs, std::vector<Identifier> generics,
                    std::initializer_list<std::pair<EnumCase, std::string_view>> cases) {
        Enumeration declaration{0, {std::string(name), {}}, {}, true, std::move(generics)};
        for (const auto& variant : cases) declaration.cases.push_back(variant.first);
        accept(std::move(declaration), docs, cases);
    };
    emit("TaskOutcome", "`awaitOutcome` 观察到的任务终态，将异常和取消与正常结果区分开。", {{"T", {}}}, {
        {{{"Completed", {}}, {{Identifier{"value", {}}, {"T", {}}}}}, "任务正常结束，提供返回值。"},
        {{{"Failed", {}}, {{Identifier{"exception", {}}, {"Exception", {}}}}}, "任务以异常结束，保留原异常。"},
        {{{"Cancelled", {}}, {{Identifier{"cleanupFailures", {}}, {"List<Exception>", {}}}}}, "任务被取消，携带清理期间发生的异常列表。"},
    });
    emit("ChannelSendResult", "不挂起的通道发送结果。", {}, {
        {{{"Sent", {}}, {}}, "值已交给接收者或成功进入缓冲。"},
        {{{"Full", {}}, {}}, "缓冲已满，或零容量通道暂无等待接收者。"},
        {{{"Closed", {}}, {}}, "通道已关闭，没有发送该值。"},
    });
    emit("ChannelReceiveResult", "不挂起的通道接收结果。", {{"T", {}}}, {
        {{{"Received", {}}, {{Identifier{"value", {}}, {"T", {}}}}}, "已取到一个值，即使该值本身是 `None`。"},
        {{{"Empty", {}}, {}}, "通道仍打开，但暂时没有可接收的值。"},
        {{{"Closed", {}}, {}}, "通道已关闭且没有剩余值。"},
    });
}

SourceAnchor functionAnchor(const Function& fn) { return {fn.file, fn.name.span}; }

bool tracksBody(const Function& fn) {
    auto name = std::string_view(fn.name.text);
    if (auto separator = name.rfind("::"); separator != name.npos) name.remove_prefix(separator + 2);
    return !fn.result.text.empty() && fn.typeParameters.empty() && fn.constant == ConstKind::None && !fn.pendingExpansion &&
        !name.contains('$') && !fn.expressions.empty() && std::holds_alternative<Block>(fn.expressions[fn.body].node);
}

struct BodyCheckSession {
    struct Change { Span before, after; };
    std::shared_ptr<EditorBodyCache> cache;
    std::map<SourceAnchor, const EditorBodyCache::Body*> candidates;
    std::vector<std::vector<Change>> changes;
    const CheckedBodyCalls* previousChecks{};
    CheckedBodyCalls* currentChecks{};
    BodyCheckStats stats;

    BodyCheckSession(const CheckedBodyCalls* previous, CheckedBodyCalls* checked) : previousChecks(previous), currentChecks(checked) {}

    BodyCheckSession(const Module& module, std::span<const Source> sources, const EditorBodyBaseline& previous) {
        if (!module.expansions.empty() || std::ranges::any_of(module.imports, [](const auto& use) { return use.kind != ImportKind::Runtime; }) ||
            std::ranges::any_of(sources, [](const Source& source) { return source.origin || source.previous; })) return;
        cache = std::make_shared<EditorBodyCache>();
        cache->frames.resize(sources.size());
        for (const auto& fn : module.functions) if (tracksBody(fn))
            cache->frames[fn.file].push_back({functionAnchor(fn), fn.expressions[fn.body].span});
        for (auto& frames : cache->frames) std::ranges::sort(frames, {}, &FunctionBodyRange::body);
        if (!previous.cache || previous.sources.size() != sources.size() || previous.cache->bodies.empty()) return;

        changes.resize(sources.size());
        for (std::size_t file = 0; file < sources.size(); ++file) {
            checkAnalysisCancellation();
            const auto& before = previous.sources[file];
            const auto& after = sources[file];
            const auto& oldFrames = previous.cache->frames[file];
            const auto& newFrames = cache->frames[file];
            if (before.path != after.path || before.moduleId != after.moduleId || before.importParent != after.importParent ||
                oldFrames.size() != newFrames.size()) { candidates.clear(); return; }
            std::string_view oldText = before.text, newText = after.text;
            std::size_t oldEnd = 0, newEnd = 0;
            for (std::size_t index = 0; index < oldFrames.size(); ++index) {
                const auto& oldFrame = oldFrames[index];
                const auto& newFrame = newFrames[index];
                if (oldFrame.body.begin < oldEnd || newFrame.body.begin < newEnd ||
                    oldText.substr(oldEnd, oldFrame.body.begin - oldEnd) != newText.substr(newEnd, newFrame.body.begin - newEnd)) {
                    candidates.clear();
                    return;
                }
                if (oldText.substr(oldFrame.body.begin, oldFrame.body.end - oldFrame.body.begin) ==
                    newText.substr(newFrame.body.begin, newFrame.body.end - newFrame.body.begin)) {
                    if (auto entry = previous.cache->bodies.find(oldFrame.name); entry != previous.cache->bodies.end())
                        candidates.emplace(newFrame.name, &entry->second);
                } else changes[file].push_back({oldFrame.body, newFrame.body});
                oldEnd = oldFrame.body.end;
                newEnd = newFrame.body.end;
            }
            if (oldText.substr(oldEnd) != newText.substr(newEnd)) { candidates.clear(); return; }
        }
    }

    bool relocate(SourceAnchor& anchor) const {
        const auto& file = changes[anchor.file];
        auto next = std::ranges::upper_bound(file, anchor.span.begin, {}, [](const Change& change) { return change.before.end; });
        if (next != file.end() && next->before.begin < anchor.span.end) return false;
        if (next != file.begin()) {
            const auto& shift = *(next - 1);
            anchor.span = {shift.after.end + anchor.span.begin - shift.before.end, shift.after.end + anchor.span.end - shift.before.end};
        }
        return true;
    }

    bool tracksResults() const { return cache || currentChecks; }

    void remember(SourceAnchor name, EditorBodyCache::Body body) {
        if (cache) cache->bodies.emplace(name, std::move(body));
        else currentChecks->emplace(name, std::move(body.calls));
    }

    void requireBody(SourceAnchor name) {
        if (cache) cache->bodies.erase(name);
        else currentChecks->erase(name);
    }

    std::optional<EditorBodyCache::Body> find(SourceAnchor name) const {
        if (previousChecks) {
            auto found = previousChecks->find(name);
            if (found == previousChecks->end()) return {};
            return EditorBodyCache::Body{{}, found->second};
        }
        auto found = candidates.find(name);
        if (found == candidates.end()) return {};
        const auto& old = *found->second;
        EditorBodyCache::Body body;
        body.editor.references = old.editor.references;
        for (auto& reference : body.editor.references) if (!relocate(reference.use) || !relocate(reference.declaration) ||
            (reference.renameTarget && !relocate(*reference.renameTarget))) return {};
        body.editor.inferredTypes = old.editor.inferredTypes;
        for (auto& hint : body.editor.inferredTypes) if (!relocate(hint.anchor)) return {};
        for (const auto& [anchor, binding] : old.editor.bindings) {
            auto current = anchor;
            auto entry = binding;
            if (!relocate(current) || (entry.typeDefinition && !relocate(*entry.typeDefinition))) return {};
            body.editor.bindings.emplace(current, entry);
        }
        body.calls = old.calls;
        for (auto& call : body.calls) if (!relocate(call)) return {};
        return body;
    }
};

void appendEditorBody(EditorIndex& editor, const EditorIndex& body) {
    editor.references.insert(editor.references.end(), body.references.begin(), body.references.end());
    editor.inferredTypes.insert(editor.inferredTypes.end(), body.inferredTypes.begin(), body.inferredTypes.end());
    editor.bindings.insert(body.bindings.begin(), body.bindings.end());
}

struct BlockedAnalysis {};

struct Callable {
    std::size_t target;
    std::optional<Function> generic;
    std::vector<Type> variables;
    mutable std::optional<Identifier> inferredResult{};
    mutable bool inferring{};
    mutable bool failedInference{};
};

struct OverloadKey {
    std::size_t typeParameters;
    std::vector<std::tuple<std::string, bool, Passing>> parameters;
    bool operator==(const OverloadKey&) const = default;
};

OverloadKey overloadKey(const Function& syntax, const auto& expand) {
    OverloadKey key{syntax.typeParameters.size(), {}};
    for (const auto& parameter : syntax.parameters) {
        auto normalized = mapTypeNames(expand(parameter.type), [&](const std::string& name) {
            if (auto slot = genericParameter(syntax, name)) return "$" + std::to_string(*slot);
            if (auto type = numberType(name)) return numberName(*type);
            if (functionTypeForm(name)) return std::string("$fn");
            return name;
        });
        key.parameters.emplace_back(std::move(normalized), parameter.variadic, parameter.passing);
    }
    return key;
}

enum class MatchKind { Exact, Number, Nullable, Literal, Upcast, User, Box };
struct ArgumentMatch {
    MatchKind kind;
    Type target{};

    std::partial_ordering compare(const ArgumentMatch& other) const {
        auto rank = [](MatchKind kind) { return kind == MatchKind::Exact ? 0 : kind == MatchKind::User ? 2 : kind == MatchKind::Box ? 3 : 1; };
        auto tier = rank(kind) <=> rank(other.kind);
        if (tier != 0) return tier;
        if (kind != other.kind) return std::partial_ordering::unordered;
        if (kind == MatchKind::Literal && target != other.target) return std::partial_ordering::unordered;
        if (kind == MatchKind::Number && integerType(target) && target.kind == other.target.kind)
            return numberWidth(target) <=> numberWidth(other.target);
        return std::partial_ordering::equivalent;
    }
};

struct OverloadMatch {
    std::size_t declaration;
    std::vector<ArgumentMatch> arguments;
    bool generic, variadic;
    std::size_t defaults;

    bool betterThan(const OverloadMatch& other) const {
        bool better = false;
        bool exact = true;
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            auto order = arguments[index].compare(other.arguments[index]);
            if (order == std::partial_ordering::unordered || order > 0) return false;
            better |= order < 0;
            exact &= arguments[index].kind == MatchKind::Exact;
        }
        if (better) return true;
        if (exact && generic != other.generic) return !generic;
        if (variadic != other.variadic) return !variadic;
        return defaults < other.defaults;
    }
};

std::vector<const OverloadMatch*> bestOverloads(const std::vector<OverloadMatch>& matches) {
    std::vector<const OverloadMatch*> best;
    for (const auto& match : matches)
        if (std::ranges::none_of(matches, [&](const auto& other) { return other.betterThan(match); })) best.push_back(&match);
    return best;
}

Function defaultFunction(const Function& original, std::size_t slot) {
    auto syntax = original;
    const auto& parameter = original.parameters[slot];
    const auto& owner = original.owner ? original.owner : original.extensionGroup;
    syntax.name.text = (owner ? owner->text + "." : "") + original.name.text + "$default$" + parameter.name.text;
    syntax.name.span = parameter.name.span;
    syntax.body = *parameter.defaultValue;
    syntax.result = parameter.type;
    syntax.throwsTypes.clear();
    syntax.operation.reset();
    syntax.owner.reset();
    syntax.isAsync = false;
    syntax.initializer = false;
    syntax.parameters.resize(slot);
    for (auto& earlier : syntax.parameters) earlier.defaultValue.reset();
    return syntax;
}

Function constructorSignature(const Aggregate& record) {
    std::vector<Parameter> parameters;
    for (const auto& field : record.fields) parameters.push_back({field.name, field.type});
    return {record.file, record.name, std::move(parameters), nominalAnnotation(record), {}, 0, {}, record.isPublic, record.typeParameters, false, {}, false, record.bounds};
}

bool traitUsesSelf(const Trait& trait) {
    auto usesSelf = [](const Identifier& annotation) {
        auto contains = [](auto&& self, const TypeForm& form) -> bool {
            return form.name == "$Self" || std::ranges::any_of(form.arguments, [&](const auto& part) { return self(self, part); });
        };
        return contains(contains, typeForm(annotation.text));
    };
    return std::ranges::any_of(trait.methods, [&](const auto& method) {
        return method.operation || usesSelf(method.result) || std::ranges::any_of(method.parameters, [&](const auto& parameter) { return usesSelf(parameter.type); }) ||
            std::ranges::any_of(method.bounds, [&](const Bound& bound) {
                return std::ranges::any_of(bound.bindings, [&](const AssociatedBinding& binding) { return usesSelf(binding.type); });
            });
    });
}

auto findRequirement(const Trait& trait, std::string_view name, bool staticMember = false) {
    return std::ranges::find_if(trait.methods, [&](const auto& method) {
        return method.name.text == name && method.staticMember == staticMember;
    });
}

struct Symbols {
    CheckedModule& module;
    const std::vector<Source>& sources;
    Names records;
    Overloads functions;
    std::vector<Names> fields;
    std::vector<Overloads> methods;
    std::vector<Overloads> enumMethods{};
    std::vector<Names> properties{};
    std::vector<Callable> callables;
    std::map<GenericInstanceKey, std::size_t> specializations;
    std::map<std::pair<Type, std::string>, std::size_t> builtinImplementations{};
    std::vector<DirectConversion> conversions{};
    std::map<std::pair<std::string, Operator>, std::vector<std::size_t>> moduleOperators{};
    std::set<Operator> operators{};
    std::map<std::tuple<Operator, Type, std::vector<Type>>, std::size_t> builtinOperators{};
    StructuralContracts contracts{};
    std::map<std::tuple<std::string, std::string, bool>, std::vector<Type>> methodVariables{};
    Names traitNames{};
    Names exceptionTypes{};
    Names enums{};
    std::vector<Names> variants{};
    std::vector<Enumeration> enumDeclarations{};
    std::vector<Aggregate> recordDeclarations{};
    std::vector<std::optional<std::size_t>> initializers{};
    std::vector<Overloads> staticMethods{};
    std::vector<Overloads> enumStaticMethods{};
    std::map<Type, Overloads> builtinStaticMethods{};
    std::vector<Names> enumProperties{};
    Names extensions{};
    std::vector<Extension> extensionDeclarations{};
    std::vector<Overloads> extensionMethods{};
    std::vector<Names> extensionProperties{};
    std::vector<std::size_t> functionCallables{};
    std::vector<std::vector<std::size_t>> visibleExtensions{};
    using NominalKey = std::pair<std::size_t, std::vector<decltype(Type{}.shapeKey())>>;
    std::map<NominalKey, Type> recordInstances{}, enumInstances{};
    std::vector<std::pair<bool, std::size_t>> activeNominals{};
    unsigned expandingNominal{};
    struct NominalCheck { Type type; const Source* source; Span site; };
    std::vector<NominalCheck> nominalChecks{};
    std::size_t nextNominalCheck{};
    bool boundsReady{};
    std::vector<std::pair<Type, std::string>> resolvingAssociated{};
    struct BindingContext { std::size_t file; Identifier type; std::vector<Identifier> parameters; std::vector<Type> variables; };
    std::map<std::pair<Type, std::string>, std::vector<BindingContext>> boundAssociations{};
    Names aliases{};
    std::vector<TypeAlias> aliasDeclarations{};
    std::vector<std::string> resolvingAliases{};
    std::function<void(std::size_t)> checkGeneric{};
    EditorIndex* editor{};
    AnalysisDiagnostics* diagnostics{};
    const Module* parsed{};
    bool typeQuery{};
    bool editorBodyEffect{};

    std::optional<SourceAnchor> typeDeclaration(Type type) const {
        auto anchor = [](const auto& syntax) -> std::optional<SourceAnchor> {
            if (syntax.name.span.begin == syntax.name.span.end) return {};
            return SourceAnchor{syntax.file, syntax.name.span};
        };
        if (type.kind == Type::Record) return anchor(module.aggregates[type.shape].syntax);
        if (type.kind == Type::Enum) return anchor(module.enums[type.shape].syntax);
        if (type.kind == Type::Exception && type.id >= firstDeclaredException) return anchor(module.exceptions[type.id - firstDeclaredException]);
        if (type.kind == Type::Dyn) return anchor(module.traits[module.dynamicTypes[type.shape].trait]);
        return {};
    }

    void indexBinding(EditorIndex* index, std::size_t file, const Identifier& name, EditorKind kind, std::optional<Type> type, unsigned modifiers) const {
        if (!index || index->probe || name.span.begin == name.span.end || name.text == "_") return;
        auto definition = type ? typeDeclaration(*type) : std::nullopt;
        index->bindings.try_emplace({file, name.span}, EditorBinding{kind, definition, modifiers});
    }

    void indexBinding(std::size_t file, const Identifier& name, EditorKind kind, std::optional<Type> type = {}, unsigned modifiers = 0) const {
        indexBinding(editor, file, name, kind, type, modifiers);
    }

    void indexSignature(const CheckedFunction& fn) const {
        if (!editor || editor->probe) return;
        const auto& syntax = fn.syntax;
        if (!syntax.initializer && !syntax.operation && syntax.name.text.contains('$')) return;
        auto kind = syntax.constant == ConstKind::Value ? EditorKind::Constant : syntax.initializer ? EditorKind::Constructor :
            syntax.property ? EditorKind::Property : syntax.owner || syntax.extensionGroup ? EditorKind::Method : EditorKind::Function;
        unsigned modifiers = syntax.isAsync ? AsyncFunction : 0u;
        if (syntax.owner && !syntax.hasReceiver && !syntax.initializer) modifiers |= StaticMember;
        if (syntax.constant == ConstKind::Value || syntax.property) modifiers |= Readonly;
        indexBinding(syntax.file, syntax.name, kind, fn.result, modifiers);
        for (auto slot = static_cast<std::size_t>(syntax.hasReceiver); slot < syntax.parameters.size(); ++slot)
            indexBinding(syntax.file, syntax.parameters[slot].name, EditorKind::Parameter, fn.locals[slot].type, fn.locals[slot].writable ? 0u : Readonly);
    }

    struct TypeTrial {
        Symbols& symbols;
        std::size_t aggregates = symbols.module.aggregates.size(), enums = symbols.module.enums.size(), tasks = symbols.module.taskResults.size(),
            sums = symbols.module.sumTypes.size(), lists = symbols.module.listElements.size(), signatures = symbols.module.signatures.size(),
            taskLocals = symbols.module.taskLocalValues.size(), channels = symbols.module.channelElements.size(), projections = symbols.module.projections.size(),
            deferredPatterns = symbols.module.deferredPatternChecks.size(), dynamicTypes = symbols.module.dynamicTypes.size();
        unsigned expanding = symbols.expandingNominal;
        std::size_t nominal = symbols.nominalChecks.size(), nextNominal = symbols.nextNominalCheck;
        bool committed{};

        ~TypeTrial() {
            if (committed) return;
            if (symbols.module.aggregates.size() != aggregates) {
                std::erase_if(symbols.recordInstances, [&](const auto& entry) { return entry.second.shape >= aggregates; });
                symbols.module.aggregates.resize(aggregates);
            }
            if (symbols.module.enums.size() != enums) {
                std::erase_if(symbols.enumInstances, [&](const auto& entry) { return entry.second.shape >= enums; });
                symbols.module.enums.resize(enums);
            }
            symbols.expandingNominal = expanding;
            symbols.nominalChecks.resize(nominal);
            symbols.nextNominalCheck = nextNominal;
            symbols.module.taskResults.resize(tasks);
            symbols.module.taskLocalValues.resize(taskLocals);
            symbols.module.channelElements.resize(channels);
            symbols.module.sumTypes.resize(sums);
            symbols.module.listElements.resize(lists);
            symbols.module.signatures.resize(signatures);
            symbols.module.projections.resize(projections);
            symbols.module.dynamicTypes.resize(dynamicTypes);
            symbols.module.deferredPatternChecks.resize(deferredPatterns);
        }
    };

    struct BodyTrial {
        Symbols& symbols;
        TypeTrial types{symbols};
        std::size_t functions = symbols.module.functions.size(), coverage = symbols.module.matchCoverage.size(),
            constants = symbols.module.blockConstants.size(), warnings = symbols.module.warnings.size(), casts = symbols.module.dynamicCasts.size(),
            valueOverrides = symbols.module.valueOverrides.size();

        bool retainsEffects() const {
            const auto& module = symbols.module;
            return symbols.editorBodyEffect || functions != module.functions.size() || coverage != module.matchCoverage.size() ||
                constants != module.blockConstants.size() || warnings != module.warnings.size() || casts != module.dynamicCasts.size() ||
                valueOverrides != module.valueOverrides.size() || types.aggregates != module.aggregates.size() ||
                types.enums != module.enums.size() || types.deferredPatterns != module.deferredPatternChecks.size();
        }

        ~BodyTrial() {
            if (types.committed) return;
            auto& module = symbols.module;
            std::erase_if(symbols.builtinImplementations, [&](const auto& entry) { return entry.second >= functions; });
            std::erase_if(symbols.builtinOperators, [&](const auto& entry) { return entry.second >= functions; });
            if (module.functions.size() != functions) {
                std::erase_if(symbols.specializations, [&](const auto& entry) { return entry.second >= functions; });
                for (auto& aggregate : module.aggregates)
                    for (auto& target : aggregate.defaultFunctions) if (target && *target >= functions) target.reset();
                module.functions.resize(functions);
            }
            std::erase_if(module.valueOverrides, [&](const auto& entry) {
                auto type = entry.first.first;
                return entry.second >= functions || (type.kind == Type::Record && type.id >= types.aggregates) ||
                    (type.kind == Type::Enum && type.id >= types.enums);
            });
            module.matchCoverage.resize(coverage);
            module.blockConstants.resize(constants);
            module.warnings.resize(warnings);
            module.dynamicCasts.resize(casts);
        }
    };

    const Function& declaration(const Callable& callable) const { return callable.generic ? *callable.generic : module.functions[callable.target].syntax; }

    const Identifier& resultAnnotation(const Callable& candidate, const Source& use, Span site);

    EditorSignature editorSignature(const Function& syntax, std::string_view spelling, std::span<const Type> known = {},
        std::string_view inferred = {}) {
        std::vector<std::string> parameters;
        auto annotation = [&](const Identifier& type) {
            if (!known.empty() && !type.text.empty()) {
                auto resolved = resolveWith(typeForm(type.text), sources[syntax.file], type.span, syntax.typeParameters,
                    [&](auto slot) -> std::optional<Type> { return slot < known.size() ? std::optional(known[slot]) : std::nullopt; });
                if (resolved) return typeName(module, *resolved);
            }
            return editorSpelling(sources[syntax.file], type);
        };
        for (const auto& parameter : syntax.parameters) parameters.push_back(annotation(parameter.type));
        auto result = inferred.empty() ? annotation(syntax.result) : std::string(inferred);
        return describeFunction(sources[syntax.file], syntax, spelling, parameters, result, enclosingParameters(syntax));
    }

    std::string declarationSite(const Function& syntax) const {
        auto site = sources[syntax.file].userSite(syntax.name.span);
        return site.file + ':' + std::to_string(site.start.line) + ':' + std::to_string(site.start.column);
    }

    std::vector<std::size_t> visibleCandidates(std::span<const std::size_t> indexes, const Source& use, bool exportedOnly = false) const {
        std::vector<std::size_t> result;
        for (auto index : indexes) {
            const auto& syntax = declaration(callables[index]);
            if (syntax.isPublic || (!exportedOnly && sources[syntax.file].moduleId == use.moduleId)) result.push_back(index);
        }
        return result;
    }

    std::vector<std::size_t> visibleFunctions(const Source& use, const Identifier& name) const {
        auto found = functions.find(linkedName(name));
        if (found == functions.end()) return {};
        if (name.internalReference) return found->second;
        return visibleCandidates(found->second, use, name.exportedOnly);
    }

    std::size_t enclosingParameters(const Function& syntax) const {
        if (syntax.extensionGroup) return extensionDeclarations[extensions.at(syntax.extensionGroup->text)].typeParameters.size();
        if (!syntax.owner) return 0;
        if (auto item = enums.find(syntax.owner->text); item != enums.end()) return enumDeclarations[item->second].typeParameters.size();
        if (auto builtin = builtinAttachment(module, syntax.owner->text)) return builtin->arity;
        return recordDeclarations[records.at(syntax.owner->text)].typeParameters.size();
    }

    const Overloads& instanceMethods(Type owner) const {
        return owner.kind == Type::Enum ? enumMethods[module.enums[owner.shape].declaration] : methods[module.aggregates[owner.shape].declaration];
    }

    const Overloads& typeMethods(Type owner) const {
        if (owner.kind == Type::Enum) return enumStaticMethods[module.enums[owner.shape].declaration];
        if (owner.kind == Type::Record) return staticMethods[module.aggregates[owner.shape].declaration];
        static const Overloads empty;
        if (builtinStaticMethods.empty()) return empty;
        auto generic = std::ranges::find(builtinGenerics, owner.kind, &BuiltinGeneric::kind);
        auto found = builtinStaticMethods.find(generic == std::end(builtinGenerics) ? owner : Type{owner.kind});
        return found == builtinStaticMethods.end() ? empty : found->second;
    }

    const Overloads* attachedBuiltinMethods(std::string_view name) const {
        if (!builtinStaticMethods.empty()) if (auto builtin = builtinAttachment(module, name)) {
            auto found = builtinStaticMethods.find(builtin->key);
            if (found != builtinStaticMethods.end()) return &found->second;
        }
        return nullptr;
    }

    const Names& instanceProperties(Type owner) const {
        return owner.kind == Type::Enum ? enumProperties[module.enums[owner.shape].declaration] : properties[module.aggregates[owner.shape].declaration];
    }

    const std::vector<Type>& instanceArguments(Type owner) const {
        return owner.kind == Type::Enum ? module.enums[owner.shape].arguments : module.aggregates[owner.shape].arguments;
    }

    std::vector<Type> memberTypeArguments(Type owner) const {
        if (owner.kind == Type::Record || owner.kind == Type::Enum) return instanceArguments(owner);
        auto generic = std::ranges::find(builtinGenerics, owner.kind, &BuiltinGeneric::kind);
        if (generic == std::end(builtinGenerics)) return {};
        auto name = std::string(generic->name);
        std::vector<Type> arguments{project(owner, name, 0).value()};
        if (!generic->parameters.back().empty()) arguments.push_back(project(owner, name, 1).value());
        return arguments;
    }

    const std::string* operatorModule(Type type) const {
        if (type.kind == Type::Record) return &sources[module.aggregates[type.shape].syntax.file].moduleId;
        if (type.kind == Type::Enum) return &sources[module.enums[type.shape].syntax.file].moduleId;
        return nullptr;
    }

    void validateOperator(const Callable& callable) {
        const auto& syntax = declaration(callable);
        auto operation = *syntax.operation;
        const auto& source = sources[syntax.file];
        auto parameter = [&](std::size_t slot) { return resolve(syntax, syntax.parameters[slot].type, callable.variables); };
        auto receiver = parameter(0);
        if (!syntax.hasReceiver) {
            auto owned = [&](Type type) {
                auto module = operatorModule(type);
                return module && *module == source.moduleId;
            };
            if (!owned(receiver) && (receiverOperator(operation) || syntax.parameters.size() == 1 || !owned(parameter(1))))
                throw at(source, syntax.name.span, "LYT0019", "顶层运算符需在操作数类型定义所在的模块声明，索引和调用需定义接收者类型");
        }
        if (operation == Operator::IndexSet) {
            auto result = resolve(syntax, syntax.result, callable.variables);
            auto reference = receiver.kind == Type::Record && module.aggregates[receiver.shape].syntax.reference;
            auto expected = reference ? Type{Type::Unit} : receiver;
            if (result != expected)
                throw at(source, syntax.result.span, "LYT0019", "索引写入运算符必须返回 " + typeName(module, expected));
        }
    }

    std::vector<std::size_t> operatorCandidates(Operator operation, std::span<const std::optional<Type>> operands, const Source& use) const {
        std::vector<std::size_t> candidates;
        if (operands.front() && operatorModule(*operands.front())) {
            const auto& members = instanceMethods(*operands.front());
            if (auto found = members.find(operatorName(operation)); found != members.end())
                candidates = visibleCandidates(found->second, use);
        }
        std::set<std::string> modules;
        for (auto operand : receiverOperator(operation) ? operands.first(1) : operands)
            if (operand) if (auto module = operatorModule(*operand)) modules.insert(*module);
        for (const auto& module : modules) {
            if (auto found = moduleOperators.find({module, operation}); found != moduleOperators.end()) {
                auto visible = visibleCandidates(found->second, use);
                candidates.insert(candidates.end(), visible.begin(), visible.end());
            }
        }
        return candidates;
    }

    std::string signature(std::size_t index, const std::string& spelling) const {
        const auto& syntax = declaration(callables[index]);
        auto format = [](const Identifier& identifier) {
            return mapTypeNames(typeForm(identifier.text), [](const std::string& name) {
                auto separator = name.rfind("::");
                return separator == name.npos ? name : name.substr(separator + 2);
            });
        };
        std::string text = spelling;
        auto owning = enclosingParameters(syntax);
        if (syntax.typeParameters.size() > owning) {
            text += '<';
            for (auto slot = owning; slot < syntax.typeParameters.size(); ++slot) {
                if (slot != owning) text += ", ";
                text += syntax.typeParameters[slot].text;
            }
            text += '>';
        }
        text += '(';
        for (auto slot = static_cast<std::size_t>(syntax.hasReceiver); slot < syntax.parameters.size(); ++slot) {
            const auto& parameter = syntax.parameters[slot];
            if (slot != syntax.hasReceiver) text += ", ";
            if (parameter.passing != Passing::Value) { text += passingName(parameter.passing); text += ' '; }
            text += format(parameter.type);
            if (parameter.variadic) text += "...";
        }
        text += ')';
        if (syntax.extensionGroup) {
            const auto& group = syntax.extensionGroup->text;
            auto separator = group.rfind("::");
            text += " in " + (separator == group.npos ? group : group.substr(separator + 2));
        }
        return text + " @ " + declarationSite(syntax);
    }

    std::optional<RequiredMethod> methodShape(Type receiver, const Callable& candidate, const Source& use, std::span<const Type> methodTypes = {}) {
        auto types = memberTypeArguments(receiver);
        auto enclosing = types.size();
        const auto& actual = declaration(candidate);
        if ((!actual.isPublic && sources[actual.file].moduleId != use.moduleId) || actual.typeParameters.size() != enclosing + methodTypes.size()) return {};
        types.insert(types.end(), methodTypes.begin(), methodTypes.end());
        if (!acceptsOwnerBounds(actual, enclosing, types, sources[actual.file], actual.name.span)) return {};
        auto type = [&](const Identifier& annotation) { return resolve(actual, annotation, types); };
        RequiredMethod result{{}, {}, type(resultAnnotation(candidate, use, actual.name.span)), actual.isAsync};
        for (auto slot = static_cast<std::size_t>(actual.hasReceiver); slot < actual.parameters.size(); ++slot) {
            const auto& parameter = actual.parameters[slot];
            if (parameter.variadic || parameter.passing != Passing::Value) return {};
            result.labels.push_back(parameter.name.text);
            result.parameters.push_back(type(parameter.type));
        }
        return result;
    }

    std::optional<std::pair<std::size_t, RequiredMethod>> shapedMethod(Type receiver, const std::string& name, const Source& use, const auto& accept) {
        if (receiver.kind != Type::Record && receiver.kind != Type::Enum) return {};
        const auto& members = instanceMethods(receiver);
        auto found = members.find(name);
        if (found == members.end()) return {};
        for (auto index : found->second) {
            auto shape = methodShape(receiver, callables[index], use);
            if (shape && accept(*shape)) return std::pair(index, std::move(*shape));
        }
        return {};
    }

    std::optional<std::size_t> valueOverride(Type type, ValueOperation operation) {
        if (type.kind != Type::Enum && (type.kind != Type::Record ||
                (operation != ValueOperation::Compare && module.aggregates[type.shape].syntax.reference))) return {};
        const auto& arguments = instanceArguments(type);
        const auto& members = instanceMethods(type);
        auto candidates = members.find(std::string(valueMethodName(operation)));
        if (candidates == members.end()) return {};
        for (auto index : candidates->second) {
            const auto& callable = callables[index];
            const auto& candidate = declaration(callable);
            if (candidate.isAsync || candidate.typeParameters.size() != arguments.size()) continue;
            bool binary = operation != ValueOperation::Hash;
            if (candidate.parameters.size() != (binary ? 2u : 1u)) continue;
            if (binary && (candidate.parameters[1].variadic || candidate.parameters[1].passing != Passing::Value || resolve(candidate, candidate.parameters[1].type, arguments) != type)) continue;
            const auto& result = resultAnnotation(callable, sources[candidate.file], candidate.name.span);
            if (resolve(candidate, result, arguments) == (operation == ValueOperation::Equal ? Type::Bool : Type::Int)) return index;
        }
        return {};
    }

    struct ValueSupport {
        std::optional<std::string> missing{};
        std::vector<std::pair<Type, std::size_t>> overrides{};
    };

    ValueSupport valueSupport(Type root, ValueOperation operation) {
        ValueSupport result;
        std::set<Type> seen;
        std::string path;
        const auto equality = operation == ValueOperation::Equal;
        const auto ordered = operation == ValueOperation::Compare;
        auto check = [&](auto&& self, Type type) -> bool {
            if (!seen.insert(type).second) return true;
            auto reject = [&](std::string reason) {
                result.missing = (path.empty() ? "" : path + "：") + std::move(reason);
                return false;
            };
            auto child = [&](Type part, const std::string& name) {
                auto length = path.size();
                path += '.' + name;
                bool supported = self(self, part);
                path.resize(length);
                return supported;
            };
            if (auto implementation = valueOverride(type, operation)) {
                if (ordered) if (auto equal = valueSupport(type, ValueOperation::Equal); equal.missing)
                    return reject(*equal.missing);
                result.overrides.emplace_back(type, *implementation);
                return true;
            }
            if (!equality && valueOverride(type, ValueOperation::Equal))
                return reject(typeName(module, type) + " 手写了 equals，需要配套的 " + std::string(valueMethodName(operation)) + " 才能满足 " + std::string(valueConstraintName(operation)));
            switch (type.kind) {
                case Type::Int: case Type::UInt: case Type::Bool: case Type::Char:
                case Type::String: case Type::Bytes: case Type::Unit: case Type::IntRange: return true;
                case Type::Real: if (!ordered) return true; break;
                case Type::Variable:
                    if (std::ranges::any_of(contracts.constraints(type), [&](const auto& name) {
                        return name == valueConstraintName(operation) || (equality && name == "Ord");
                    })) return true;
                    break;
                case Type::Record: {
                    const auto& record = module.aggregates[type.shape];
                    if (record.syntax.reference) {
                        if (ordered) return reject(typeName(module, type) + " 需要 compareTo 才能满足 Ord");
                        return equality || reject(typeName(module, type) + " 按身份比较，但没有默认 Hash；请使用显式哈希回调");
                    }
                    for (std::size_t slot = 0; slot < record.fields.size(); ++slot) {
                        if (!child(record.fields[slot], record.syntax.fields[slot].name.text)) return false;
                    }
                    return true;
                }
                case Type::Enum: {
                    const auto& item = module.enums[type.shape];
                    for (std::size_t variant = 0; variant < item.payloads.size(); ++variant) {
                        const auto& entry = item.syntax.cases[variant];
                        for (std::size_t slot = 0; slot < item.payloads[variant].size(); ++slot) {
                            const auto& field = entry.fields[slot];
                            auto name = field.name ? field.name->text : std::to_string(slot + 1);
                            if (!child(item.payloads[variant][slot], entry.name.text + '.' + name)) return false;
                        }
                    }
                    return true;
                }
                case Type::FrozenList: return child(module.listElements[type.shape], "FrozenList 元素");
                case Type::Option: return child(module.sumTypes[type.shape].success, "Some");
                case Type::Result:
                    return child(module.sumTypes[type.shape].success, "Ok") && child(module.sumTypes[type.shape].failure, "Err");
                case Type::Task: case Type::List: case Type::CPtr: case Type::ManagedHandle:
                case Type::TaskLocal: case Type::Exception: case Type::Channel:
                    if (equality) return true;
                    break;
                default: break;
            }
            return reject(typeName(module, type) + " 未提供 " + std::string(valueConstraintName(operation)));
        };
        check(check, root);
        return result;
    }

    std::optional<std::string> valuePairMismatch(Type root) {
        std::vector<Type> pending{root};
        std::set<Type> seen;
        while (!pending.empty()) {
            auto type = pending.back();
            pending.pop_back();
            if (!seen.insert(type).second) continue;
            if (type.kind == Type::Record || type.kind == Type::Enum) {
                auto equality = valueOverride(type, ValueOperation::Equal).has_value();
                auto hashing = valueOverride(type, ValueOperation::Hash).has_value();
                if (equality != hashing) return typeName(module, type) + " 的 equals 与 hashCode 必须同时提供，才能用于要求 Eq + Hash 的键";
                if (!equality) {
                    auto append = [&](const auto& fields) { pending.insert(pending.end(), fields.begin(), fields.end()); };
                    if (type.kind == Type::Record) append(module.aggregates[type.shape].fields);
                    else for (const auto& fields : module.enums[type.shape].payloads) append(fields);
                }
            } else if (type.kind == Type::Option || type.kind == Type::Result) {
                const auto& shape = module.sumTypes[type.shape];
                pending.push_back(shape.success);
                if (type.kind == Type::Result) pending.push_back(shape.failure);
            } else if (type.kind == Type::FrozenList) pending.push_back(module.listElements[type.shape]);
        }
        return {};
    }

    void bindValueOperations(ValueOperation operation, const ValueSupport& support, const Source& use, Span site) {
        editorBodyEffect |= !support.overrides.empty();
        for (auto [type, index] : support.overrides) {
            auto key = std::pair{type, operation};
            if (module.valueOverrides.contains(key)) continue;
            const auto& target = callables[index];
            auto function = target.generic ? instantiate(index, instanceArguments(type), use, site) : target.target;
            module.valueOverrides.emplace(key, function);
        }
    }

    enum class MemberContext { Ordinary, Unsafe, AsyncBody };
    struct BuiltinMember { Callee callee; RequiredMethod shape; MemberContext context; std::string_view documentation; };

    void builtinMembers(Type type, std::string_view filter, auto&& accept) {
        auto emit = [&](std::string_view name, Callee callee, Type result, std::string_view documentation,
                        std::vector<std::string> labels = {}, std::vector<Type> parameters = {}, MemberContext context = MemberContext::Ordinary) {
            if (filter.empty() || filter == name) accept(name, BuiltinMember{callee, {std::move(labels), std::move(parameters), result, false}, context, documentation});
        };
        auto matches = [&](std::string_view name) { return filter.empty() || name == filter; };
        builtinProperties(type, "size", [&](auto name, Type result, auto, auto docs) { emit(name, Callee::Size, result, docs); });
        if (type.kind == Type::List) {
            auto element = module.listElements[type.shape];
            emit("add", Callee::ListAdd, Type::Unit, "把一个值追加到列表末尾，原列表及其别名都会看到变化。", {"value"}, {element});
            emit("clear", Callee::ListClear, Type::Unit, "就地清空列表，保留容量以供后续追加。已有浅快照保留原内容。");
            emit("removeAt", Callee::ListRemoveAt, element, "移除零基下标处的元素并返回它，后续项前移；越界抛出 `BoundsError`。", {"index"}, {Type::Int});
        }
        if (type.kind == Type::List || type.kind == Type::FrozenList) {
            emit("slice", Callee::ListSlice, type, type.kind == Type::List ?
                "按 `..` 闭区间或 `..<` 半开区间取独立的浅拷贝；越界或倒序抛出 `BoundsError`。" :
                "按 `..` 或 `..<` 取只读浅切片；越界或倒序抛出 `BoundsError`。", {"range"}, {Type::IntRange});
            if (matches("getOrNone") || matches("firstOrNone") || matches("lastOrNone")) {
                auto optional = sum(Type::Option, module.listElements[type.shape]);
                emit("getOrNone", Callee::ListGetOrNone, optional, "按零基下标读取；负数或越界返回 `None`，读取到空的可选元素返回 `Some(None)`。", {"index"}, {Type::Int});
                emit("firstOrNone", Callee::ListFirstOrNone, optional, "返回首项，空列表返回 `None`。");
                emit("lastOrNone", Callee::ListLastOrNone, optional, "返回末项，空列表返回 `None`。");
            }
        }
        if (type.kind == Type::Channel) {
            auto element = module.channelElements[type.shape];
            if (matches("send")) emit("send", Callee::ChannelSend, task(Type::Unit),
                "构造发送冷任务；无可用空间或接收者时等待，通道关闭则抛出 `ChannelClosed`。", {"value"}, {element});
            if (matches("receive") || matches("next")) {
                auto result = task(sum(Type::Option, element));
                emit("receive", Callee::ChannelReceive, result, "构造接收冷任务；关闭后仍按序排空缓冲，只有关闭且无剩余消息才返回 `None`。");
                emit("next", Callee::ChannelReceive, result, "异步迭代的接收步骤，与 `receive()` 相同；关闭且排空后结束迭代。");
            }
            if (matches("trySend")) emit("trySend", Callee::ChannelTrySend, enumType(enums.at("ChannelSendResult"), {}, sources.front(), {}),
                "立即尝试发送，不等待空间；返回已发送、暂时发不出或已关闭。", {"value"}, {element});
            if (matches("tryReceive")) emit("tryReceive", Callee::ChannelTryReceive, enumType(enums.at("ChannelReceiveResult"), {element}, sources.front(), {}),
                "立即尝试接收；区分收到值、暂时无值和关闭且排空。");
            emit("asyncIterator", Callee::ChannelIterator, type, "返回通道自身供 `for await` 消费，不复制消息；提前结束循环不会自动关闭通道。");
            emit("close", Callee::ChannelClose, Type::Unit, "关闭通道，可重复调用。唤醒等待的发送者使其失败，保留缓冲消息供接收端读完。");
        }
        if (type.kind == Type::Task) emit("cancel", Callee::TaskCancel, Type::Unit,
            "向该任务请求协作式取消，不等待清理完成，也不强制中断正在执行的原生调用。", {}, {}, MemberContext::AsyncBody);
        if (type == Type::String) emit("toBytes", Callee::ToBytes, Type::Bytes, "返回文本的 UTF-8 字节，保留内嵌 NUL，不附加终止符。");
        if (type == Type::Bytes) {
            emit("slice", Callee::BytesSlice, Type::Bytes, "按字节切片，不检查 UTF-8；越界或倒序抛出 `BoundsError`。", {"range"}, {Type::IntRange});
            emit("toHex", Callee::BytesHex, Type::String, "每字节编码成两个小写十六进制字符，不加前缀或分隔符。");
        }
        if (matches("toString")) {
            if (builtInDisplay(type)) emit("toString", Callee::ToString, Type::String,
                type == Type::String ? "返回原字符串。" : type == Type::Char ? "把一个 Unicode 标量转成字符串。" :
                type == Type::Bool ? "格式化为 `true` 或 `false`。" : "将数值格式化为不依赖系统区域设置的字符串。");
            if (type == Type::Bytes) emit("toString", Callee::DecodeUtf8, sum(Type::Option, Type::String),
                "按 UTF-8 解码完整字节串；无效序列返回 `None`，不插入替换字符。");
        }
        if (type.kind == Type::TaskLocal && matches("get")) emit("get", Callee::LocalGet, sum(Type::Option, module.taskLocalValues[type.shape]),
            "读取当前作用域为该键绑定的值，未绑定返回 `None`。");
        if (type.kind == Type::Option || type.kind == Type::Result) {
            auto success = module.sumTypes[type.shape].success;
            auto optional = type.kind == Type::Option;
            emit(optional ? "isSome" : "isOk", Callee::SumPresent, Type::Bool,
                optional ? "判断是否为 `Some`。" : "判断是否为 `Ok`。");
            emit(optional ? "isNone" : "isErr", Callee::SumAbsent, Type::Bool,
                optional ? "判断是否为 `None`。" : "判断是否为 `Err`。");
            emit("unwrap", Callee::SumUnwrap, success, optional ?
                "取出 `Some` 的值；遇到 `None` 时抛出 `UnwrapError`。\n\n```lyra\nSome(42).unwrap()\n```" :
                "取出 `Ok` 的值；遇到 `Err` 时抛出附带失败信息的 `UnwrapError`。\n\n```lyra\nval result: Result<Int,String> = Ok(42)\nresult.unwrap()\n```");
            emit("expect", Callee::SumUnwrap, success, "取出成功值；失败时抛出带指定消息的 `UnwrapError`。", {"message"}, {Type::String});
            if (!optional && matches("failureInfo")) emit("failureInfo", Callee::FailureInfo, sum(Type::Option, Type::Error),
                "在 `Err` 时返回包含原始失败与错误历史的共同 `Error`；`Ok` 返回 `None`，不改变原结果。");
        }
        if (type == Type::Error) emit("withSuppressed", Callee::ErrorSuppress, Type::Error,
            "构造带新增附加失败的错误值，主错误和原值保持不变。", {"error"}, {Type::Error});
        if (type == Type::Any) {
            emit("typeName", Callee::ReflectTypeName, Type::String, "返回装箱值的可读运行时类型名，而不是 `Any`。");
            emit("fieldCount", Callee::ReflectFieldCount, Type::Int, "统计结构体或类的公开字段，其他值返回 `0`。");
            if (matches("fieldNames")) emit("fieldNames", Callee::ReflectFieldName, list(Type::String), "返回公开字段名列表，不包含私有字段或计算属性。");
            if (matches("field")) emit("field", Callee::ReflectField, sum(Type::Option, Type::Any),
                "读取指定公开字段，保留其具体运行时类型；缺失或不可见时返回 `None`。", {"name"}, {Type::String});
        }
        if (type == Type::CCallback) {
            if (matches("takeError")) emit("takeError", Callee::CallbackTakeError, sum(Type::Option, Type::Exception),
                "取走第一条尚未读取的回调异常；没有失败返回 `None`，关闭后仍可取走已有异常。");
            emit("context", Callee::CallbackContext, Type::CPtr, "返回传给 C 回调的首个实参，即登记的上下文指针；关闭后返回空指针。", {}, {}, MemberContext::Unsafe);
            emit("function", Callee::CallbackFunction, Type::CPtr, "返回 C ABI 函数地址，用匹配的函数签名调用；关闭后返回空指针。", {}, {}, MemberContext::Unsafe);
            emit("close", Callee::CallbackClose, Type::Unit,
                "释放回调登记，可重复调用。必须先在 C 端停止并等所有回调返回，不能在该回调内部关闭。", {}, {}, MemberContext::Unsafe);
        }
        if (type == Type::CPtr || type == Type::ManagedHandle) {
            emit("isNull", Callee::PtrIsNull, Type::Bool, "检查是否为空指针，不访问指向的内存。");
        }
        if (type == Type::CPtr) {
            emit("free", Callee::PtrFree, Type::Unit, "释放由同一 C 分配器分配的基址；不可释放借用指针或偏移地址，也不能重复释放。", {}, {}, MemberContext::Unsafe);
            emit("offset", Callee::PtrOffset, Type::CPtr, "按有符号字节数偏移指针，不读写和不检查边界；不可用来释放原分配。", {"bytes"}, {Type::Int}, MemberContext::Unsafe);
        }
        if (numericType(type)) {
            emit("abs", Callee::NumericAbs, type, type.kind == Type::Int ? "返回绝对值；最小负值无对应正值，抛出 `ArithmeticError`。" :
                type.kind == Type::UInt ? "返回原值，无符号整数本身非负。" : "返回浮点绝对值，移除符号；NaN 仍为 NaN。");
            bool real = type.kind == Type::Real;
            emit("min", Callee::NumericMin, type, real ? "取较小值，传播 NaN；两个零的符号不同时取 `-0.0`。" : "取两个数中较小的值。", {"other"}, {type});
            emit("max", Callee::NumericMax, type, real ? "取较大值，传播 NaN；两个零的符号不同时取 `+0.0`。" : "取两个数中较大的值。", {"other"}, {type});
            emit("clamp", Callee::NumericClamp, type, real ? "将值限制在闭区间内；边界倒序或任一参数为 NaN 时抛出 `ArithmeticError`。" :
                "将值限制在闭区间内；下界大于上界时抛出 `ArithmeticError`。", {"lower", "upper"}, {type, type});
            if (real) {
                emit("isFinite", Callee::IsFinite, Type::Bool, "判断是否为有限浮点值；NaN 和正负无穷大都返回 `false`。");
                emit("isNaN", Callee::IsNaN, Type::Bool, "判断是否为 NaN，不依赖相等比较。");
                emit("isInfinite", Callee::IsInfinite, Type::Bool, "判断是否为正无穷大或负无穷大；NaN 返回 `false`。");
            }
        }
        auto conversion = [&](std::string_view name) {
            if (!name.starts_with("to")) return;
            auto targetName = name.substr(2);
            bool checked = targetName.ends_with("Checked");
            if (checked) targetName.remove_suffix(7);
            if (auto target = numberType(targetName); target && (checked ? integerType(*target) : target->kind == Type::Real)) {
                if (checked) emit(name, Callee::ToIntegerChecked, sum(Type::Option, *target), type.kind == Type::Real ?
                    "精确转为目标整数；超出范围、有小数部分、NaN 或无穷大时返回 `None`，不截断。" :
                    "检查目标整数能否表示这个值；越界（包括负数转无符号）时返回 `None`，不回绕。");
                else emit(name, Callee::ToReal, *target, "转为目标浮点类型，按目标精度舍入，可能损失精度。");
            }
        };
        auto pointerAccess = [&](std::string_view name) {
            bool write = name.starts_with("write");
            if (!write && !name.starts_with("read")) return;
            auto suffix = name.substr(write ? 5 : 4);
            auto value = suffix == "CPtr" ? std::optional(Type{Type::CPtr}) : numberType(suffix);
            if (!value) return;
            if (write) emit(name, Callee::PtrWrite, Type::Unit, "在字节偏移处按值类型的原生布局写入；地址有效、对齐及同步由调用方保证。",
                {"offset", "value"}, {Type::Int, *value}, MemberContext::Unsafe);
            else emit(name, Callee::PtrRead, *value, "在字节偏移处按返回类型的原生布局读取；地址有效、对齐及同步由调用方保证。",
                {"offset"}, {Type::Int}, MemberContext::Unsafe);
        };
        if (!filter.empty()) {
            if (numericType(type)) conversion(filter);
            if (type == Type::CPtr) pointerAccess(filter);
        } else if (numericType(type) || type == Type::CPtr) {
            for (const auto& target : editorBuiltins(true)) {
                auto numeric = numberType(target.label);
                if (numericType(type) && numeric) conversion("to" + target.label + (integerType(*numeric) ? "Checked" : ""));
                if (type == Type::CPtr && (numeric || target.label == "CPtr")) {
                    pointerAccess("read" + target.label);
                    pointerAccess("write" + target.label);
                }
            }
        }
    }

    void builtinProperties(Type type, std::string_view filter, auto&& accept) {
        auto emit = [&](std::string_view name, auto result, std::string_view documentation, std::size_t slot = 0) {
            if (filter.empty() || filter == name) accept(name, result(), slot, documentation);
        };
        auto integer = [] { return Type{Type::Int}; };
        auto string = [] { return Type{Type::String}; };
        if (type.kind == Type::List || type.kind == Type::FrozenList) emit("size", integer, "当前列表的元素数，空列表为 `0`。");
        if (type == Type::Bytes) emit("size", integer, "所含字节数，不尝试按文本解码。");
        if (type == Type::String) {
            emit("size", integer, "Unicode 标量数量，不是 UTF-8 字节数或字素数量。");
            emit("byteSize", integer, "UTF-8 编码的字节数，包括内容中的 NUL。");
        }
        if (type == Type::Char) emit("codePoint", [] { return number(Type::UInt, 32); }, "这个 Unicode 标量的数值码点。");
        if (type.kind == Type::IntRange) {
            constexpr std::string_view docs[] = {"区间的起始值。", "区间的结束边界，是否纳入由 `inclusive` 决定。", "闭区间 `..` 为真，半开区间 `..<` 为假。"};
            static_assert(std::size(docs) == std::size(rangeFields));
            for (std::size_t slot = 0; slot < std::size(rangeFields); ++slot)
                emit(rangeFieldNames[slot], [&] { return rangeFields[slot]; }, docs[slot], slot);
        }
        if (type.kind == Type::Exception) {
            emit("message", string, "异常的可读消息，不包含附加失败列表。", static_cast<std::size_t>(ExceptionMember::Message));
            emit("taskFailures", [&] { return list(Type::Exception); }, "与主异常一起报告的其他子任务失败。", static_cast<std::size_t>(ExceptionMember::TaskFailures));
            emit("cleanupFailures", [&] { return list(Type::Exception); }, "展开期间发生的附加清理失败；主异常仍保留。", static_cast<std::size_t>(ExceptionMember::CleanupFailures));
            if (type == unwrapError) emit("failure", [&] { return sum(Type::Option, Type::Error); },
                "解包 `Err` 时保留的业务失败；解包 `None` 或没有原始失败时返回 `None`。", static_cast<std::size_t>(ExceptionMember::Failure));
        }
        if (type == Type::Error) {
            emit("message", string, "用于展示的业务错误消息。", static_cast<std::size_t>(ErrorMember::Message));
            emit("original", [] { return Type{Type::Any}; }, "装箱后的原始错误值，可用 `as? T` 检查具体类型。", static_cast<std::size_t>(ErrorMember::Original));
            emit("cause", [&] { return sum(Type::Option, Type::Error); }, "原有错误的前因，没有前因时返回 `None`。", static_cast<std::size_t>(ErrorMember::Cause));
            emit("suppressed", [&] { return list(Type::Error); }, "附加失败的列表快照；修改列表不改变此错误。", static_cast<std::size_t>(ErrorMember::Suppressed));
        }
    }

    std::optional<BuiltinMember> builtinMember(Type type, std::string_view name, bool contextual = false) {
        std::optional<BuiltinMember> result;
        builtinMembers(type, name, [&](auto, BuiltinMember member) {
            if (contextual || member.context == MemberContext::Ordinary) result = std::move(member);
        });
        return result;
    }

    std::size_t builtinImplementation(Type owner, const std::string& name, const BuiltinMember& builtin, std::size_t file, Span site) {
        editorBodyEffect = true;
        auto [entry, inserted] = builtinImplementations.try_emplace({owner, name}, module.functions.size());
        if (!inserted) return entry->second;
        auto annotation = [&](Type type) { return Identifier{typeName(module, type, true), site}; };
        Identifier receiver{"$receiver", site};
        std::vector<Parameter> parameters{{receiver, annotation(owner)}};
        std::vector<Expr> body{{site, receiver}};
        Call call{{name, site}, {}, 0};
        for (auto type : builtin.shape.parameters) {
            Identifier parameter{"$arg" + std::to_string(parameters.size()), site};
            parameters.push_back({parameter, annotation(type)});
            call.arguments.push_back({{}, body.size()});
            body.push_back({site, std::move(parameter)});
        }
        auto tail = body.size();
        body.push_back({site, std::move(call)});
        addConcrete(prepare({file, {"$builtin$" + name, site}, std::move(parameters), annotation(builtin.shape.result), std::move(body), tail}));
        return entry->second;
    }

    RequiredMethod requiredShape(Type owner, const Trait& trait, const TraitMethod& method, const Source& use, Span site, std::span<const Type> methodTypes = {}) {
        auto types = trait.associated;
        types.push_back({"$Self", {}});
        types.insert(types.end(), method.typeParameters.begin(), method.typeParameters.end());
        auto resolve = [&](const Identifier& annotation) {
            return resolveWith(typeForm(annotation.text), sources[trait.file], annotation.span, types, [&](std::size_t slot) {
                if (slot > trait.associated.size()) return methodTypes[slot - trait.associated.size() - 1];
                return slot == trait.associated.size() ? owner : projectionType(owner, trait.associated[slot].text, use, site);
            }).value();
        };
        RequiredMethod shape{{}, {}, resolve(method.result), method.asynchronous};
        for (const auto& parameter : method.parameters) {
            shape.labels.push_back(parameter.name.text);
            shape.parameters.push_back(resolve(parameter.type));
        }
        return shape;
    }

    Function requirement(const Trait& trait, const TraitMethod& method) {
        auto types = trait.associated;
        types.push_back({"$Self", {}});
        types.insert(types.end(), method.typeParameters.begin(), method.typeParameters.end());
        auto bounds = method.bounds;
        for (auto& bound : bounds) bound.parameter += trait.associated.size() + 1;
        Function signature{trait.file, method.name, method.parameters, method.result, {}, 0, {}, trait.isPublic,
            std::move(types), method.asynchronous, {}, false, std::move(bounds)};
        signature.header = method.span;
        return signature;
    }

    std::vector<Type> requirementTypes(Type owner, const Trait& trait, const Source& use, Span site, std::span<const Type> methodTypes = {}) {
        std::vector<Type> types;
        for (const auto& member : trait.associated) types.push_back(projectionType(owner, member.text, use, site));
        types.push_back(owner);
        types.insert(types.end(), methodTypes.begin(), methodTypes.end());
        return types;
    }

    const std::vector<Type>& traitMethodVariables(const Trait& trait, const TraitMethod& method) const {
        return methodVariables.at({trait.name.text, method.name.text, method.staticMember});
    }

    bool supportsBounds(const Function& actual, std::size_t actualSkip, const Function& required, std::size_t requiredSkip,
        std::span<const Type> actualTypes, std::span<const Type> requiredTypes) {
        for (const auto& bound : actual.bounds) if (bound.parameter >= actualSkip) {
            auto matches = [&](const Bound& promised) {
                if (promised.parameter != bound.parameter - actualSkip + requiredSkip || bound.trait.text != promised.trait.text) return false;
                for (const auto& binding : bound.bindings) {
                    auto same = [&](const AssociatedBinding& other) {
                        if (other.member.text != binding.member.text) return false;
                        return resolve(actual, binding.type, actualTypes) == resolve(required, other.type, requiredTypes);
                    };
                    if (!std::ranges::any_of(promised.bindings, same)) return false;
                }
                return true;
            };
            if (!std::ranges::any_of(required.bounds, matches)) return false;
        }
        return true;
    }

    bool acceptsOwnerBounds(const Function& method, std::size_t enclosing, std::span<const Type> types, const Source& use, Span site) {
        if (!method.attached) return true;
        std::vector<Bound> bounds;
        for (const auto& bound : method.bounds) if (bound.parameter < enclosing) bounds.push_back(bound);
        if (bounds.empty()) return true;
        TypeTrial transaction{*this};
        try {
            requireBounds(bounds, method.file, types, use, site, method.typeParameters);
            transaction.committed = true;
            return true;
        } catch (const Diagnostic& error) {
            if (error.code != "LYG0005") throw;
            return false;
        }
    }

    bool compatibleRequirements(Type owner, const Trait& provided, const TraitMethod& method, const Trait& required, const TraitMethod& want,
        const Source& use, Span site) {
        if (method.staticMember != want.staticMember || method.typeParameters.size() != want.typeParameters.size()) return false;
        const auto& arguments = traitMethodVariables(required, want);
        if (requiredShape(owner, provided, method, use, site, arguments) != requiredShape(owner, required, want, use, site, arguments)) return false;
        auto actual = requirement(provided, method);
        auto expected = requirement(required, want);
        return supportsBounds(actual, provided.associated.size() + 1, expected, required.associated.size() + 1,
            requirementTypes(owner, provided, use, site, arguments), requirementTypes(owner, required, use, site, arguments));
    }

    std::optional<Type> builtinOperatorResult(Operator operation, Type owner, std::span<const Type> parameters) const {
        if (operation == Operator::Invoke) {
            if (owner.kind != Type::Closure) return {};
            const auto& shape = module.signatures[owner.shape];
            if (std::ranges::equal(shape.parameters, parameters)) return shape.result;
            return {};
        }
        if (operation == Operator::Negate) return owner.kind == Type::Int || owner.kind == Type::Real ? std::optional(owner) : std::nullopt;
        if (operation == Operator::Not) return owner == Type::Bool ? std::optional(owner) : std::nullopt;
        if (operation == Operator::Complement) return integerType(owner) ? std::optional(owner) : std::nullopt;
        auto right = parameters.front();
        if (operation == Operator::Index || operation == Operator::IndexSet) {
            if (right != Type::Int) return {};
            if (operation == Operator::IndexSet)
                return owner.kind == Type::List && module.listElements[owner.shape] == parameters[1] ? std::optional(Type{Type::Unit}) : std::nullopt;
            if (owner.kind == Type::List || owner.kind == Type::FrozenList) return module.listElements[owner.shape];
            if (owner == Type::String) return Type::Char;
            if (owner == Type::Bytes) return number(Type::UInt, 8);
            return {};
        }
        if (operation == Operator::ClosedRange || operation == Operator::OpenRange)
            return losslessNumber(owner, Type::Int) && losslessNumber(right, Type::Int) ? std::optional(Type{Type::IntRange}) : std::nullopt;
        if (operation == Operator::ShiftLeft || operation == Operator::ShiftRight)
            return integerType(owner) && integerType(right) ? std::optional(owner) : std::nullopt;
        if (operation == Operator::Add && owner == right && (owner == Type::String || owner == Type::Bytes)) return owner;
        if (operation <= Operator::Remainder && owner.kind == Type::Real && right.kind == Type::Real)
            return number(Type::Real, std::max(numberWidth(owner), numberWidth(right)));
        return commonInteger(owner, right);
    }

    std::size_t builtinOperatorTarget(Operator operation, Type owner, const RequiredMethod& shape, std::size_t file, Span site) {
        editorBodyEffect = true;
        auto [entry, inserted] = builtinOperators.try_emplace({operation, owner, shape.parameters}, module.functions.size());
        if (!inserted) return entry->second;
        std::vector<Parameter> parameters;
        std::vector<Expr> expressions;
        auto append = [&](auto node) {
            auto id = expressions.size();
            expressions.push_back({site, std::move(node)});
            return id;
        };
        auto addParameter = [&](Type type) {
            Identifier name{"$operand" + std::to_string(parameters.size()), site};
            parameters.push_back({name, {typeName(module, type, true), site}});
            append(std::move(name));
        };
        addParameter(owner);
        for (auto type : shape.parameters) addParameter(type);
        ExprId body;
        switch (operation) {
            case Operator::Invoke: {
                Call call{{"()", site}, {}, {}, {}, 0};
                for (ExprId id = 1; id < expressions.size(); ++id) call.arguments.push_back({{}, id});
                body = append(std::move(call));
                break;
            }
            case Operator::Index: body = append(Index{0, 1, site}); break;
            case Operator::IndexSet: body = append(Binary{Op::Set, site, append(Index{0, 1, site}), 2}); break;
            case Operator::Negate: body = append(Unary{Op::Sub, site, 0}); break;
            case Operator::Not: body = append(Unary{Op::Not, site, 0}); break;
            case Operator::Complement: body = append(Unary{Op::Complement, site, 0}); break;
            case Operator::ClosedRange: case Operator::OpenRange:
                body = append(RangeValue{0, 1, operation == Operator::ClosedRange, site}); break;
            default: body = append(Binary{static_cast<Op>(static_cast<int>(Op::Add) + static_cast<int>(operation)), site, 0, 1}); break;
        }
        Function syntax{file, {operatorName(operation), site}, std::move(parameters), {typeName(module, shape.result, true), site}, std::move(expressions), body};
        syntax.builtinOperatorBody = true;
        addConcrete(prepare(std::move(syntax)));
        return entry->second;
    }

    struct OperatorImplementation { std::size_t candidate; std::vector<Type> types; };

    std::optional<OperatorImplementation> matchOperator(Type owner, const Trait& trait, const TraitMethod& method,
        std::span<const Type> methodTypes, const RequiredMethod& shape, const Source& use, Span site) {
        auto concrete = std::vector<Type>{owner};
        concrete.insert(concrete.end(), shape.parameters.begin(), shape.parameters.end());
        std::vector<std::optional<Type>> operands{concrete.begin(), concrete.end()};
        auto candidates = operatorCandidates(*method.operation, operands, sources[trait.file]);
        std::vector<OperatorImplementation> matches;
        auto contract = requirement(trait, method);
        auto requiredTypes = requirementTypes(owner, trait, use, site, methodTypes);
        for (auto index : candidates) {
            const auto& callable = callables[index];
            const auto& syntax = declaration(callable);
            if (syntax.parameters.size() != concrete.size()) continue;
            auto types = std::vector<Type>{};
            if (syntax.hasReceiver) {
                types = instanceArguments(owner);
                auto enclosing = types.size();
                if (syntax.typeParameters.size() != enclosing + methodTypes.size()) continue;
                types.insert(types.end(), methodTypes.begin(), methodTypes.end());
                if (!acceptsOwnerBounds(syntax, enclosing, types, use, site)) continue;
                if (!supportsBounds(syntax, enclosing, contract, trait.associated.size() + 1, types, requiredTypes)) continue;
            } else if (callable.generic) {
                std::vector<GenericArgument<Type>> actuals;
                for (std::size_t slot = 0; slot < concrete.size(); ++slot) actuals.push_back({slot, concrete[slot], site});
                try {
                    types = inferGenericArguments<Type>(syntax, {{std::string(operatorSpelling(*method.operation)), site}, {}}, site,
                        {}, actuals, shape.result, use, [&](Type type) { return typeName(module, type); },
                        [&](Type value, const std::string& name, std::size_t slot) { return project(value, name, slot); }, commonInteger,
                        [&](const Identifier& annotation) { return expandAliases(annotation, sources[syntax.file]); });
                    requireBounds(syntax, types, use, site);
                } catch (const Diagnostic&) { continue; }
            }
            if (resolve(syntax, syntax.result, types) != shape.result) continue;
            bool matchesSignature = true;
            for (std::size_t slot = 0; slot < concrete.size(); ++slot) {
                const auto& param = syntax.parameters[slot];
                if (param.passing != Passing::Value || param.variadic || resolve(syntax, param.type, types) != concrete[slot] ||
                    (slot && param.name.text != shape.labels[slot - 1])) { matchesSignature = false; break; }
            }
            if (matchesSignature) matches.push_back({index, std::move(types)});
        }
        auto independent = [&](const auto& match) {
            const auto& syntax = declaration(callables[match.candidate]);
            return syntax.typeParameters.size() == enclosingParameters(syntax);
        };
        if (std::ranges::any_of(matches, independent)) std::erase_if(matches, [&](const auto& match) { return !independent(match); });
        if (matches.size() > 1) {
            auto name = "operator " + std::string(operatorSpelling(*method.operation));
            auto error = at(use, site, "LYT0019", "约束的运算符实现存在歧义：" + name);
            for (const auto& match : matches) {
                const auto& syntax = declaration(callables[match.candidate]);
                auto detail = signature(match.candidate, name);
                error.message += "\n  " + detail;
                error.notes.push_back({sources[syntax.file].userSite(syntax.name.span), std::move(detail)});
            }
            throw error;
        }
        return matches.empty() ? std::nullopt : std::optional(std::move(matches.front()));
    }

    std::optional<std::size_t> matchingImplementation(Type owner, const Trait& trait, const TraitMethod& method, const Source& use, Span site) {
        if (!method.staticMember && owner.kind != Type::Record && owner.kind != Type::Enum) return {};
        const auto& members = method.staticMember ? typeMethods(owner) : instanceMethods(owner);
        auto found = members.find(method.name.text);
        if (found == members.end()) return {};
        const auto& arguments = traitMethodVariables(trait, method);
        auto required = requirement(trait, method);
        auto shape = requiredShape(owner, trait, method, use, site, arguments);
        auto types = memberTypeArguments(owner);
        const auto enclosing = types.size();
        types.insert(types.end(), arguments.begin(), arguments.end());
        for (auto index : found->second) {
            const auto& candidate = declaration(callables[index]);
            auto actual = methodShape(owner, callables[index], use, arguments);
            if (!actual || *actual != shape || !supportsBounds(candidate, enclosing, required, trait.associated.size() + 1,
                    types, requirementTypes(owner, trait, use, site, arguments))) continue;
            return index;
        }
        return {};
    }

    const Trait& interfaceTrait(Type owner) const { return module.traits[module.dynamicTypes[owner.shape].trait]; }

    const TraitMethod* interfaceMethod(Type owner, const Trait& required, const TraitMethod& method, const Source& use, Span site) {
        const auto& trait = interfaceTrait(owner);
        auto match = findRequirement(trait, method.name.text, method.staticMember);
        if (match == trait.methods.end() || !compatibleRequirements(owner, trait, *match, required, method, use, site)) return nullptr;
        return &*match;
    }

    std::optional<std::size_t> traitTarget(Type owner, const Trait& trait, const TraitMethod& method, std::span<const Type> arguments,
        const Source& use, std::size_t file, Span site) {
        if (method.operation) {
            auto shape = requiredShape(owner, trait, method, use, site, arguments);
            if (auto implementation = matchOperator(owner, trait, method, arguments, shape, use, site)) {
                const auto& candidate = callables[implementation->candidate];
                return candidate.generic ? instantiate(implementation->candidate, implementation->types, use, site) : candidate.target;
            }
            if (builtinOperatorResult(*method.operation, owner, shape.parameters) == shape.result)
                return builtinOperatorTarget(*method.operation, owner, shape, file, site);
            return {};
        }
        if (!method.staticMember && arguments.empty()) if (auto builtin = builtinMember(owner, method.name.text)) {
            if (builtin->shape == requiredShape(owner, trait, method, use, site))
                return builtinImplementation(owner, method.name.text, *builtin, file, site);
        }
        auto selected = matchingImplementation(owner, trait, method, use, site);
        if (!selected) return {};
        const auto& candidate = callables[*selected];
        if (!candidate.generic) return candidate.target;
        auto types = memberTypeArguments(owner);
        types.insert(types.end(), arguments.begin(), arguments.end());
        return instantiate(*selected, types, use, site);
    }

    std::size_t traitDefault(Type owner, const TraitMethod& method, std::span<const Type> arguments, const Source& use, Span site) {
        std::vector<Type> types{owner};
        types.insert(types.end(), arguments.begin(), arguments.end());
        auto target = functions.at(method.defaultFunction->text).front();
        return instantiate(target, types, use, site);
    }

    struct BoundMethod { const Trait* trait; const TraitMethod* method; RequiredMethod shape; std::vector<std::string> alternatives{}; };

    std::optional<BoundMethod> boundMember(Type owner, const std::string& name, const Source& use, Span site, bool staticMember = false) {
        std::optional<BoundMethod> result;
        for (const auto& bound : contracts.constraints(owner)) {
            if (valueConstraint(bound)) continue;
            const auto& trait = contracts.declaration(bound);
            auto method = findRequirement(trait, name, staticMember);
            if (method == trait.methods.end()) continue;
            auto shape = requiredShape(owner, trait, *method, use, site, traitMethodVariables(trait, *method));
            if (!result) result = BoundMethod{&trait, &*method, std::move(shape)};
            else if (!compatibleRequirements(owner, trait, *method, *result->trait, *result->method, use, site) ||
                     !compatibleRequirements(owner, *result->trait, *result->method, trait, *method, use, site))
                throw at(use, site, "LYG0006", "结构约束 " + result->trait->name.text + " 和 " + bound + " 为成员提供了冲突签名：" + name);
            else result->alternatives.push_back(bound);
        }
        return result;
    }

    void requireBounds(std::span<const Bound> bounds, std::size_t file, std::span<const Type> types, const Source& use, Span site,
        std::span<const Identifier> parameters = {}) {
        const auto& definition = sources[file];
        auto nameOf = [&](Type type) { return typeName(module, type); };
        for (const auto& bound : bounds) {
            if (bound.trait.text != "Eq" && bound.trait.text != "Ord") continue;
            if (!std::ranges::any_of(bounds, [&](const Bound& other) { return other.parameter == bound.parameter && other.trait.text == "Hash"; })) continue;
            if (auto mismatch = valuePairMismatch(types[bound.parameter]))
                throw at(use, site, "LYG0005", nameOf(types[bound.parameter]) + " 不满足 Eq + Hash：" + *mismatch);
        }
        for (const auto& bound : bounds) {
            auto actual = types[bound.parameter];
            if (auto operation = valueConstraint(bound.trait.text)) {
                if (auto support = valueSupport(actual, *operation); support.missing)
                    throw at(use, site, "LYG0005", nameOf(actual) + " 不满足 " + bound.trait.text + "：" + *support.missing);
                continue;
            }
            const auto& trait = contracts.declaration(bound.trait.text);
            auto fail = [&](const std::string& reason) { return at(use, site, "LYG0005", nameOf(actual) + " 不满足 " + trait.name.text + "：" + reason); };
            for (const auto& member : trait.associated)
                if (!associatedType(actual, member.text, definition, site)) throw fail("缺少可见关联类型 " + member.text);
            for (const auto& binding : bound.bindings) {
                auto provided = projectionType(actual, binding.member.text, definition, site);
                auto required = resolveWith(typeForm(binding.type.text), definition, binding.type.span, parameters, [&](auto slot) { return types[slot]; }).value();
                if (provided != required) throw fail("关联类型 " + binding.member.text + " 需要 " + nameOf(required) + "，实际为 " + nameOf(provided));
            }
            for (const auto& method : trait.methods) {
                const auto& name = method.name.text;
                auto expected = requiredShape(actual, trait, method, definition, site, traitMethodVariables(trait, method));
                std::optional<RequiredMethod> found;
                auto candidate = [&](const Trait& provided) {
                    auto member = findRequirement(provided, name, method.staticMember);
                    if (member == provided.methods.end()) return false;
                    return compatibleRequirements(actual, provided, *member, trait, method, definition, site);
                };
                if (actual.kind == Type::Variable) {
                    if (std::ranges::any_of(contracts.constraints(actual), [&](const auto& available) { return !valueConstraint(available) && candidate(contracts.declaration(available)); })) continue;
                } else if (actual.kind == Type::Dyn) {
                    if (candidate(module.traits[module.dynamicTypes[actual.shape].trait])) continue;
                } else {
                    if (method.operation) {
                        if (matchOperator(actual, trait, method, traitMethodVariables(trait, method), expected, use, site) ||
                            builtinOperatorResult(*method.operation, actual, expected.parameters) == expected.result || method.defaultFunction) continue;
                        throw fail("需要精确匹配的 operator " + std::string(operatorSpelling(*method.operation)));
                    }
                    if (!method.staticMember && method.typeParameters.empty()) if (auto builtin = builtinMember(actual, name)) {
                        if (builtin->shape == expected) continue;
                        found = std::move(builtin->shape);
                    }
                    if (matchingImplementation(actual, trait, method, definition, site)) continue;
                    if (method.staticMember || actual.kind == Type::Record || actual.kind == Type::Enum) {
                        const auto& table = method.staticMember ? typeMethods(actual) : instanceMethods(actual);
                        if (auto candidates = table.find(name); candidates != table.end()) for (auto index : candidates->second) {
                            found = methodShape(actual, callables[index], definition, traitMethodVariables(trait, method));
                            if (found) break;
                        }
                    }
                }
                if (method.defaultFunction) continue;
                auto reason = found ? "，实际为 " + describeRequirement(name, *found, nameOf, method.staticMember) : "，缺少可见方法 " + name;
                throw fail("需要 " + describeRequirement(name, expected, nameOf, method.staticMember) + reason);
            }
        }
    }

    void requireBounds(const Function& target, std::span<const Type> types, const Source& use, Span site) {
        requireBounds(target.bounds, target.file, types, use, site, target.typeParameters);
    }

    void validateNominalBounds() {
        if (!boundsReady || expandingNominal) return;
        while (nextNominalCheck < nominalChecks.size()) {
            const auto pending = nominalChecks[nextNominalCheck++];
            auto validate = [&](const auto& instance) {
                requireBounds(instance.syntax.bounds, instance.syntax.file, instance.arguments, *pending.source, pending.site, instance.syntax.typeParameters);
            };
            if (pending.type.kind == Type::Record) validate(module.aggregates[pending.type.shape]);
            else validate(module.enums[pending.type.shape]);
        }
    }

    static bool contextual(Type type) { return type.shape != type.id; }

    static bool sameShapes(std::span<const Type> left, std::span<const Type> right) {
        return std::ranges::equal(left, right, {}, &Type::shapeKey, &Type::shapeKey);
    }

    static std::vector<Type> canonicalTypes(std::span<const Type> types) {
        std::vector<Type> result;
        result.reserve(types.size());
        std::ranges::transform(types, std::back_inserter(result), &Type::canonical);
        return result;
    }

    template<class Shapes, class Shape, class Matches>
    static std::size_t internShape(Shapes& shapes, Shape shape, const Matches& matches) {
        auto found = std::ranges::find_if(shapes, [&](const auto& other) { return matches(shape, other); });
        auto index = static_cast<std::size_t>(found - shapes.begin());
        if (found == shapes.end()) shapes.push_back(std::move(shape));
        return index;
    }

    Type unaryType(Type::Kind kind, std::vector<Type>& types, Type result) const {
        auto intern = [&](Type item) { return internShape(types, item, [](Type a, Type b) { return a.shapeKey() == b.shapeKey(); }); };
        auto identity = intern(result.canonical());
        return {kind, identity, contextual(result) ? intern(result) : identity};
    }

    Type task(Type result) const { return unaryType(Type::Task, module.taskResults, result); }
    Type taskLocal(Type value) const { return unaryType(Type::TaskLocal, module.taskLocalValues, value); }
    Type channel(Type element) const { return unaryType(Type::Channel, module.channelElements, element); }
    Type list(Type element) const { return unaryType(Type::List, module.listElements, element); }
    Type frozenList(Type element) const { return unaryType(Type::FrozenList, module.listElements, element); }

    Type instantiateBuiltin(Type::Kind kind, std::span<const Type> arguments) const {
        switch (kind) {
            case Type::List: return list(arguments.front());
            case Type::FrozenList: return frozenList(arguments.front());
            case Type::Task: return task(arguments.front());
            case Type::TaskLocal: return taskLocal(arguments.front());
            case Type::Channel: return channel(arguments.front());
            case Type::Option: return sum(kind, arguments.front());
            case Type::Result: return sum(kind, arguments.front(), arguments.back());
            default: throw std::logic_error("invalid builtin generic type");
        }
    }

    Type dynamicType(std::size_t trait, std::vector<Type> bindings) const {
        auto intern = [&](std::vector<Type> types) {
            return internShape(module.dynamicTypes, DynamicType{trait, std::move(types)}, [](const auto& a, const auto& b) {
                return a.trait == b.trait && sameShapes(a.bindings, b.bindings);
            });
        };
        if (!std::ranges::any_of(bindings, contextual)) return {Type::Dyn, intern(std::move(bindings))};
        auto identity = intern(canonicalTypes(bindings));
        return {Type::Dyn, identity, intern(std::move(bindings))};
    }

    Type closure(std::vector<Type> parameters, Type result, bool receiver = false) const {
        auto intern = [&](FunctionShape shape) {
            return internShape(module.signatures, std::move(shape), [](const auto& a, const auto& b) {
                return a.receiver == b.receiver && a.result.shapeKey() == b.result.shapeKey() && sameShapes(a.parameters, b.parameters);
            });
        };
        if (!receiver && !contextual(result) && !std::ranges::any_of(parameters, contextual))
            return {Type::Closure, intern({std::move(parameters), result})};
        auto identity = intern({canonicalTypes(parameters), result.canonical()});
        return {Type::Closure, identity, intern({std::move(parameters), result, receiver})};
    }

    Type sum(Type::Kind kind, Type success, Type failure = Type::Unit) const {
        auto intern = [&](Type good, Type bad) {
            return internShape(module.sumTypes, SumTypes{good, bad}, [](const auto& a, const auto& b) {
                return a.success.shapeKey() == b.success.shapeKey() && a.failure.shapeKey() == b.failure.shapeKey();
            });
        };
        auto identity = intern(success.canonical(), failure.canonical());
        return {kind, identity, contextual(success) || contextual(failure) ? intern(success, failure) : identity};
    }

    std::optional<Type> project(Type value, const std::string& name, std::size_t slot) const {
        auto argument = [&](const auto& instance) -> std::optional<Type> {
            if (instance.syntax.name.text == name && slot < instance.arguments.size()) return instance.arguments[slot];
            return {};
        };
        if (value.kind == Type::Record) return argument(module.aggregates[value.shape]);
        if (value.kind == Type::Enum) return argument(module.enums[value.shape]);
        if (value.kind == Type::Dyn && name.starts_with("$dyn:") && slot == 0) {
            const auto& shape = module.dynamicTypes[value.shape];
            const auto& trait = module.traits[shape.trait];
            auto equal = name.find('=');
            if (equal != name.npos && std::string_view(name).substr(5, equal - 5) == trait.name.text) {
                auto member = std::ranges::find(trait.associated, name.substr(equal + 1), &Identifier::text);
                if (member != trait.associated.end()) return shape.bindings[member - trait.associated.begin()];
            }
        }
        if (functionTypeForm(name) && value.kind == Type::Closure) {
            const auto& shape = module.signatures[value.shape];
            if (slot < shape.parameters.size()) return shape.parameters[slot];
            if (slot == shape.parameters.size()) return shape.result;
        }
        if (name == "Task" && value.kind == Type::Task && slot == 0) return module.taskResults[value.shape];
        if (name == "TaskLocal" && value.kind == Type::TaskLocal && slot == 0) return module.taskLocalValues[value.shape];
        if (name == "Channel" && value.kind == Type::Channel && slot == 0) return module.channelElements[value.shape];
        if (name == "List" && value.kind == Type::List && slot == 0) return module.listElements[value.shape];
        if (name == "FrozenList" && value.kind == Type::FrozenList && slot == 0) return module.listElements[value.shape];
        if (name == "Range" && value == Type::IntRange && slot == 0) return Type::Int;
        if (name == "Option" && value.kind == Type::Option && slot == 0) return module.sumTypes[value.shape].success;
        if (name == "Result" && value.kind == Type::Result && slot < 2) return slot ? module.sumTypes[value.shape].failure : module.sumTypes[value.shape].success;
        return std::nullopt;
    }

    std::optional<std::vector<Type>> extensionTypes(std::size_t index, Type receiver) {
        const auto& group = extensionDeclarations[index];
        std::vector<std::optional<Type>> inferred(group.typeParameters.size());
        auto match = [&](auto&& self, const TypeForm& form, Type actual) -> bool {
            if (form.arguments.empty()) {
                auto parameter = std::ranges::find(group.typeParameters, form.name, &Identifier::text);
                if (parameter == group.typeParameters.end()) return actual == resolveForm(form, sources[group.file], group.receiver.span, nullptr, {});
                auto& result = inferred[parameter - group.typeParameters.begin()];
                if (!result) result = actual;
                return *result == actual;
            }
            if (functionTypeForm(form.name) && (actual.kind != Type::Closure || form.arguments.size() != module.signatures[actual.shape].parameters.size() + 1)) return false;
            for (std::size_t slot = 0; slot < form.arguments.size(); ++slot) {
                auto argument = project(actual, form.name, slot);
                if (!argument || !self(self, form.arguments[slot], *argument)) return false;
            }
            return true;
        };
        if (!match(match, expandAliases(group.receiver, sources[group.file]), receiver)) return {};
        std::vector<Type> result;
        for (auto type : inferred) result.push_back(type.value());
        return result;
    }

    bool abstract(Type type) const {
        switch (type.kind) {
            case Type::Variable: case Type::Projection: return true;
            case Type::Record: return module.aggregates[type.shape].abstract;
            case Type::Enum: return module.enums[type.shape].abstract;
            case Type::Task: return abstract(module.taskResults[type.shape]);
            case Type::TaskLocal: return abstract(module.taskLocalValues[type.shape]);
            case Type::Channel: return abstract(module.channelElements[type.shape]);
            case Type::List: case Type::FrozenList: return abstract(module.listElements[type.shape]);
            case Type::Option: return abstract(module.sumTypes[type.shape].success);
            case Type::Result: return abstract(module.sumTypes[type.shape].success) || abstract(module.sumTypes[type.shape].failure);
            case Type::Dyn: return std::ranges::any_of(module.dynamicTypes[type.shape].bindings, [&](Type binding) { return abstract(binding); });
            case Type::Closure: {
                const auto& shape = module.signatures[type.shape];
                return abstract(shape.result) || std::ranges::any_of(shape.parameters, [&](Type parameter) { return abstract(parameter); });
            }
            default: return false;
        }
    }

    std::optional<Type> associatedType(Type owner, const std::string& member, const Source& source, Span site) {
        if (member == "Item" && (owner.kind == Type::List || owner.kind == Type::FrozenList)) return module.listElements[owner.shape];
        auto makeKey = [&] { return std::pair(owner, member); };
        auto enter = [&](const auto& key) {
            if (std::ranges::find(resolvingAssociated, key) != resolvingAssociated.end())
                throw at(source, site, "LYG0007", "关联类型形成循环：" + typeName(module, owner) + '.' + member);
            if (resolvingAssociated.size() >= 128) throw at(source, site, "LYG0004", "关联类型展开过深：" + member);
            resolvingAssociated.push_back(key);
        };
        struct PopAssociation { decltype(resolvingAssociated)& stack; ~PopAssociation() { stack.pop_back(); } };
        if (owner.kind == Type::Dyn) {
            const auto& shape = module.dynamicTypes[owner.shape];
            const auto& associated = module.traits[shape.trait].associated;
            auto found = std::ranges::find(associated, member, &Identifier::text);
            return found == associated.end() ? std::nullopt : std::optional(shape.bindings[found - associated.begin()]);
        }
        if (owner.kind == Type::Variable) {
            auto key = makeKey();
            if (auto bound = boundAssociations.find(key); bound != boundAssociations.end()) {
                enter(key);
                PopAssociation restore{resolvingAssociated};
                std::optional<Type> result;
                for (const auto& binding : bound->second) {
                    const auto& definition = sources[binding.file];
                    auto type = resolveWith(typeForm(binding.type.text), definition, binding.type.span, binding.parameters,
                        [&](auto slot) { return binding.variables[slot]; }).value();
                    if (result && result != type) throw at(definition, binding.type.span, "LYG0007", "关联类型绑定冲突：" + member);
                    result = type;
                }
                return result;
            }
            for (const auto& bound : contracts.constraints(owner)) {
                if (valueConstraint(bound)) continue;
                const auto& members = contracts.declaration(bound).associated;
                if (std::ranges::find(members, member, &Identifier::text) == members.end()) continue;
                TypeProjection projection{owner, member};
                auto found = std::ranges::find(module.projections, projection);
                auto id = static_cast<std::size_t>(found - module.projections.begin());
                if (found == module.projections.end()) module.projections.push_back(std::move(projection));
                return Type{Type::Projection, id};
            }
            return {};
        }
        if (owner.kind != Type::Record) return {};
        const auto& record = module.aggregates[owner.shape];
        const auto& definition = sources[record.syntax.file];
        auto found = std::ranges::find_if(record.syntax.associated, [&](const auto& entry) { return entry.name.text == member; });
        if (found == record.syntax.associated.end() || (!found->isPublic && source.moduleId != definition.moduleId)) return {};
        enter(makeKey());
        PopAssociation restore{resolvingAssociated};
        return resolveWith(typeForm(found->type.text), definition, found->type.span, record.syntax.typeParameters,
            [&](std::size_t slot) { return record.arguments[slot]; });
    }

    Type projectionType(Type owner, const std::string& member, const Source& source, Span site) {
        if (auto type = associatedType(owner, member, source, site)) return *type;
        throw at(source, site, "LYG0007", typeName(module, owner) + " 没有可见关联类型 " + member);
    }

    static NominalKey nominalKey(std::size_t declaration, std::span<const Type> arguments) {
        NominalKey key{declaration, {}};
        key.second.reserve(arguments.size());
        std::ranges::transform(arguments, std::back_inserter(key.second), &Type::shapeKey);
        return key;
    }

    Type recordType(std::size_t declaration, std::vector<Type> arguments, const Source& source, Span span) {
        editorBodyEffect |= !arguments.empty();
        const auto& syntax = recordDeclarations[declaration];
        if (arguments.size() != syntax.typeParameters.size())
            throw at(source, span, "LYG0001", syntax.name.text + " 需要 " + std::to_string(syntax.typeParameters.size()) + " 个类型实参");
        auto key = nominalKey(declaration, arguments);
        if (auto found = recordInstances.find(key); found != recordInstances.end()) return found->second;
        std::optional<Type> canonical;
        if (std::ranges::any_of(arguments, contextual)) {
            canonical = recordType(declaration, canonicalTypes(arguments), source, span);
            if (auto found = recordInstances.find(key); found != recordInstances.end()) return found->second;
        }
        if (!canonical && std::ranges::find(activeNominals, std::pair{false, declaration}) != activeNominals.end())
            throw at(source, span, "LYG0004", "递归类型在展开时改变了类型实参：" + syntax.name.text);
        if (expandingNominal >= 128 || recordInstances.size() >= 4096)
            throw at(source, span, "LYG0004", "记录类型实例展开过深或超出编译单元实例预算：" + syntax.name.text);
        auto shape = module.aggregates.size();
        Type type{Type::Record, canonical ? canonical->id : shape, shape};
        bool symbolic = std::ranges::any_of(arguments, [&](Type argument) { return abstract(argument); });
        recordInstances.emplace(std::move(key), type);
        auto& record = module.aggregates.emplace_back(syntax, std::vector<Type>{}, declaration, std::move(arguments), symbolic);
        activeNominals.emplace_back(false, declaration);
        struct Pop { std::vector<std::pair<bool, std::size_t>>& stack; ~Pop() { stack.pop_back(); } } restore{activeNominals};
        ++expandingNominal;
        for (const auto& field : syntax.fields) {
            auto resolved = resolveWith(typeForm(field.type.text), sources[syntax.file], field.type.span, syntax.typeParameters,
                [&](std::size_t slot) { return record.arguments[slot]; });
            record.fields.push_back(resolved.value());
        }
        --expandingNominal;
        if (!syntax.bounds.empty()) nominalChecks.push_back({type, &source, span});
        validateNominalBounds();
        return type;
    }

    TypeForm expandAliases(const Identifier& annotation, const Source& source) const {
        return expandTypeAliases(annotation, source, [&](const auto& name) -> const TypeAlias* {
            auto found = aliases.find(name);
            return found == aliases.end() ? nullptr : &aliasDeclarations[found->second];
        });
    }

    std::optional<Type> resolveAlias(const TypeAlias& alias, std::span<const Type> arguments, const Source& source, Span span) {
        if (std::ranges::find(resolvingAliases, alias.name.text) != resolvingAliases.end())
            throw at(source, span, "LYT0003", "透明类型别名形成循环：" + alias.name.text);
        if (resolvingAliases.size() >= 128) throw at(source, span, "LYG0004", "类型别名展开过深：" + alias.name.text);
        resolvingAliases.push_back(alias.name.text);
        struct Pop { std::vector<std::string>& stack; ~Pop() { stack.pop_back(); } } restore{resolvingAliases};
        return resolveWith(typeForm(alias.target.text), sources[alias.file], alias.target.span, alias.typeParameters,
            [&](auto slot) { return arguments[slot]; });
    }

    Type enumType(std::size_t declaration, std::vector<Type> arguments, const Source& source, Span span) {
        editorBodyEffect |= !arguments.empty();
        const auto& syntax = enumDeclarations[declaration];
        if (arguments.size() != syntax.typeParameters.size())
            throw at(source, span, "LYG0001", syntax.name.text + " 需要 " + std::to_string(syntax.typeParameters.size()) + " 个类型实参");
        auto key = nominalKey(declaration, arguments);
        if (auto found = enumInstances.find(key); found != enumInstances.end()) return found->second;
        std::optional<Type> canonical;
        if (std::ranges::any_of(arguments, contextual)) {
            canonical = enumType(declaration, canonicalTypes(arguments), source, span);
            if (auto found = enumInstances.find(key); found != enumInstances.end()) return found->second;
        }
        if (!canonical && std::ranges::find(activeNominals, std::pair{true, declaration}) != activeNominals.end())
            throw at(source, span, "LYG0004", "递归枚举在展开时改变了类型实参：" + syntax.name.text);
        if (expandingNominal >= 128 || enumInstances.size() >= 4096)
            throw at(source, span, "LYG0004", "枚举类型实例展开过深或超出编译单元实例预算：" + syntax.name.text);
        auto shape = module.enums.size();
        Type type{Type::Enum, canonical ? canonical->id : shape, shape};
        bool symbolic = std::ranges::any_of(arguments, [&](Type argument) { return abstract(argument); });
        enumInstances.emplace(std::move(key), type);
        auto& instance = module.enums.emplace_back(syntax, std::vector<std::vector<Type>>{}, declaration, std::move(arguments), symbolic);
        activeNominals.emplace_back(true, declaration);
        struct Pop { std::vector<std::pair<bool, std::size_t>>& stack; ~Pop() { stack.pop_back(); } } restore{activeNominals};
        ++expandingNominal;
        for (const auto& entry : syntax.cases) {
            auto& payload = instance.payloads.emplace_back();
            for (const auto& field : entry.fields) {
                auto resolved = resolveWith(typeForm(field.type.text), sources[syntax.file], field.type.span, syntax.typeParameters,
                    [&](std::size_t slot) { return instance.arguments[slot]; });
                payload.push_back(resolved.value());
            }
        }
        --expandingNominal;
        if (!syntax.bounds.empty()) nominalChecks.push_back({type, &source, span});
        validateNominalBounds();
        return type;
    }

    template<class Lookup>
    std::optional<Type> resolveWith(const TypeForm& form, const Source& source, Span span, std::span<const Identifier> parameters, const Lookup& lookup) {
        auto phaseName = std::string_view(form.name);
        if (phaseName.starts_with("$dyn:")) phaseName.remove_prefix(5);
        if (phaseName.starts_with(pendingTypedDeclaration))
            throw at(source, span, "LYM0004", "编译期阶段环：类型查询依赖尚未生成的类型宏声明");
        if (form.name.starts_with("$dyn:")) {
            auto name = form.name.substr(5);
            auto found = traitNames.find(name);
            if (found == traitNames.end()) throw missingName(source, span, "LYG0005", "找不到动态接口 trait：" + name, MissingNameKind::Constraint, name);
            const auto& trait = module.traits[found->second];
            if (std::ranges::any_of(trait.methods, &TraitMethod::staticMember))
                throw at(source, span, "LYG0007", "含静态方法的 trait 只能用于静态约束：" + name);
            if (traitUsesSelf(trait)) throw at(source, span, "LYG0007", "签名使用 Self 的 trait 只能用于静态约束：" + name);
            const auto& associated = trait.associated;
            if (form.arguments.size() != associated.size())
                throw at(source, span, "LYG0007", "动态接口必须绑定 trait 的全部关联类型：" + name);
            std::vector<Type> bindings(associated.size());
            for (const auto& binding : form.arguments) {
                auto member = binding.name.substr(6);
                auto atMember = std::ranges::find(associated, member, &Identifier::text);
                if (atMember == associated.end()) throw at(source, span, "LYG0007", "动态接口没有关联类型：" + member);
                auto value = resolveWith(binding.arguments.front(), source, span, parameters, lookup);
                if (!value) return {};
                bindings[atMember - associated.begin()] = *value;
            }
            return dynamicType(found->second, std::move(bindings));
        }
        if (form.arguments.empty()) {
            auto found = std::ranges::find(parameters, form.name, &Identifier::text);
            if (found != parameters.end()) return lookup(static_cast<std::size_t>(found - parameters.begin()));
            if (auto type = numberType(form.name)) return type;
            if (form.name == "$never") return Type::Never;
            if (isSdkManagedHandle(source, form.name)) return Type::ManagedHandle;
            for (const auto& item : scalarTypes) if (form.name == typeName(module, item.type)) return item.type;
            if (auto exception = builtinException(form.name)) return *exception;
            if (auto exception = exceptionTypes.find(form.name); exception != exceptionTypes.end()) return Type{Type::Exception, exception->second + firstDeclaredException};
        }
        auto alias = aliases.find(form.name);
        if (alias != aliases.end() && form.arguments.size() != aliasDeclarations[alias->second].typeParameters.size())
            throw at(source, span, "LYT0003", "类型别名的类型实参数量不符：" + form.name);
        std::vector<Type> arguments;
        for (const auto& part : form.arguments) {
            auto value = resolveWith(part, source, span, parameters, lookup);
            if (!value) return std::nullopt;
            arguments.push_back(*value);
        }
        if (alias != aliases.end()) return resolveAlias(aliasDeclarations[alias->second], arguments, source, span);
        if (form.name.starts_with("$assoc:")) return projectionType(arguments.front(), form.name.substr(7), source, span);
        if (functionTypeForm(form.name)) {
            auto result = arguments.back();
            arguments.pop_back();
            return closure(std::move(arguments), result, form.name == "$receiverFn");
        }
        auto builtin = std::ranges::find(builtinGenerics, form.name, &BuiltinGeneric::name);
        if (builtin != std::end(builtinGenerics) && arguments.size() == (builtin->parameters.back().empty() ? 1u : 2u))
            return instantiateBuiltin(builtin->kind, arguments);
        if (form.name == "Range") {
            if (arguments.size() == 1 && arguments.front() == Type::Int) return Type::IntRange;
            throw at(source, span, "LYT0003", "区间类型目前只支持 Range<Int>");
        }
        if (auto record = records.find(form.name); record != records.end()) return recordType(record->second, std::move(arguments), source, span);
        if (auto item = enums.find(form.name); item != enums.end()) return enumType(item->second, std::move(arguments), source, span);
        throw missingName(source, span, "LYT0003", "找不到类型或类型实参数量不符：" + form.name, MissingNameKind::Type, form.name);
    }

    Type resolveForm(const TypeForm& form, const Source& source, Span span, const Function* signature, std::span<const Type> types) {
        return resolveWith(form, source, span, signature ? std::span<const Identifier>(signature->typeParameters) : std::span<const Identifier>{}, [&](std::size_t slot) { return types[slot]; }).value();
    }

    Type resolve(const Source& source, const Identifier& name) {
        return resolveForm(typeForm(name.text), source, name.span, nullptr, {});
    }

    Type resolve(const Function& signature, const Identifier& name, std::span<const Type> types) {
        return resolveForm(typeForm(name.text), sources[signature.file], name.span, &signature, types);
    }

    CheckedFunction prepare(Function syntax, std::span<const Type> arguments = {}) {
        auto result = syntax.result.text.empty() ? Type{Type::Unit} : resolve(syntax, syntax.result, arguments);
        std::vector<Local> locals;
        for (const auto& param : syntax.parameters) {
            auto type = resolve(syntax, param.type, arguments);
            locals.push_back({.type = param.variadic ? list(type) : type, .writable = param.passing == Passing::Ref, .passing = param.passing});
        }
        std::vector<CheckedExpr> expressions(syntax.expressions.size());
        CheckedFunction function{std::move(syntax), result, std::move(locals), std::move(expressions)};
        for (const auto& annotation : function.syntax.throwsTypes) {
            const auto& source = sources[function.syntax.file];
            auto type = resolve(function.syntax, annotation, arguments);
            if (type.kind != Type::Exception) throw at(source, annotation.span, "LYE0003", "throws 需要 Exception 或其具名子类型");
            if (std::ranges::find(function.throwsTypes, type) != function.throwsTypes.end()) throw at(source, annotation.span, "LYE0003", "throws 重复标注了同一个异常类型");
            function.throwsTypes.push_back(type);
        }
        return function;
    }

    void addConcrete(CheckedFunction function) {
        auto& target = module.functions.emplace_back(std::move(function));
        target.defaultFunctions.resize(target.syntax.parameters.size());
        for (std::size_t slot = 0; slot < target.syntax.parameters.size(); ++slot) if (target.syntax.parameters[slot].defaultValue) {
            target.defaultFunctions[slot] = module.functions.size();
            module.functions.push_back(prepare(defaultFunction(target.syntax, slot)));
        }
    }

    std::size_t instantiate(std::size_t declaration, const std::vector<Type>& arguments, const Source& source, Span site) {
        editorBodyEffect = true;
        GenericInstanceKey key{declaration, {}};
        for (auto type : arguments) key.arguments.push_back(typeName(module, type, true));
        if (auto found = specializations.find(key); found != specializations.end()) return found->second;
        if (specializations.size() >= 4096) throw at(source, site, "LYG0004", "此编译单元的泛型函数实例超过 4096 个");
        if (checkGeneric) checkGeneric(declaration);
        auto index = module.functions.size();
        const auto& callable = callables[declaration];
        auto syntax = *callable.generic;
        syntax.result = resultAnnotation(callable, source, site);
        addConcrete(prepare(specializeGeneric(std::move(syntax), key.arguments)));
        specializations.emplace(std::move(key), index);
        return index;
    }

    void bindFieldDefaults(Type type, std::span<const std::size_t> slots, const Source& source, Span site) {
        editorBodyEffect = true;
        auto& record = module.aggregates[type.shape];
        record.defaultFunctions.resize(record.fields.size());
        for (auto slot : slots) {
            if (record.defaultFunctions[slot]) continue;
            auto helper = functions.at(fieldDefaultName(record.syntax.name.text, record.syntax.fields[slot].name.text)).front();
            record.defaultFunctions[slot] = record.arguments.empty() ? callables[helper].target : instantiate(helper, record.arguments, source, site);
        }
    }
};

Diagnostic mismatch(const CheckedModule& module, const Source& source, Span span, Type expected, Type actual) {
    auto error = at(source, span, "LYT0001", "期望 " + typeName(module, expected) + "，实际是 " + typeName(module, actual));
    error.expected = typeName(module, expected);
    error.actual = typeName(module, actual);
    return error;
}

Diagnostic uncoveredPattern(const Source& source, Span site, PatternUse use, const std::string& missing) {
    auto detail = use == PatternUse::Binding ? "val 解构必须匹配所有可能的值；例如不匹配 " :
        use == PatternUse::Loop ? "for 解构必须匹配所有可能的元素；例如不匹配 " : "match 未穷尽，缺少分支：";
    return at(source, site, "LYT0012", detail + missing);
}

struct Checker {
    struct ValueJoin {
        const Checker* owner;
        std::vector<std::pair<Type, Span>> types{};
        std::vector<ExprId> numbers{};
        std::optional<Diagnostic> missingContext{};
        bool nullable{};
    };
    CheckedFunction& fn;
    const Source& source;
    CheckedModule& module;
    Symbols& symbols;
    std::vector<Names> scopes;
    std::span<const Type> variables{};
    struct LoopScope { ExprId id; const Identifier* label; };
    std::vector<LoopScope> loops{};
    struct WorkerScope { ExprId id; std::size_t firstLocal; std::optional<Type> result; ValueJoin* returns{}; bool compileTime{}; };
    std::vector<WorkerScope> workers{};
    std::vector<std::optional<ExprId>> catchOwners{};
    struct LambdaHints { std::vector<std::optional<Type>> types; bool receiver{}; };
    std::map<ExprId, LambdaHints> lambdaHints{};
    struct Receiver { std::size_t slot; const Identifier* label{}; bool lambda{}; };
    std::vector<Receiver> receivers{};
    std::vector<std::optional<ExprId>> implicitReceivers{};
    bool probing{};
    ValueJoin* inferredReturn{};
    using Facts = std::map<std::size_t, std::optional<Type>>;
    Facts present{};
    unsigned unsafeDepth{};
    std::optional<std::pair<ExprId, ValueJoin*>> collectingTail{};
    bool reachable{true};
    std::optional<std::size_t> functionIndex{};
    EditorIndex* editor{};
    std::size_t indexedReferences{};
    std::size_t indexedLocals{};
    std::vector<bool>* observedExpressions{};
    struct AssignmentExpressions {
        std::optional<ExprId> calculation, setter;
        ExprId previous{}, receiver{}, offset{}, getter{}, updated{};
    };
    std::map<ExprId, AssignmentExpressions> assignmentExpressions{};
    std::map<ExprId, ExprId> invocationValues{};
    struct TraitOperator {
        const Trait* trait;
        const TraitMethod* method;
        std::vector<std::string> alternatives;
    };
    using OperatorChoice = std::variant<std::monostate, std::size_t, TraitOperator>;
    struct OperatorSearch {
        using Key = std::pair<ExprId, std::optional<std::string>>;
        Facts facts;
        bool reachable;
        std::map<Key, OperatorChoice> choices{};
        struct Scope {
            OperatorSearch*& current;
            OperatorSearch* previous = current;
            ~Scope() { current = previous; }
        };
    };
    OperatorSearch* operatorSearch{};

    static bool overloadableBinary(Op op) { return op >= Op::Add && op <= Op::Shr; }

    Checker trial(CheckedFunction& body) const {
        Checker trial{body, source, module, symbols, scopes, variables, loops, workers,
            catchOwners, lambdaHints, receivers, implicitReceivers, true, inferredReturn,
            present, unsafeDepth, collectingTail, reachable};
        if (editor && editor->probe) trial.editor = editor;
        trial.assignmentExpressions = assignmentExpressions;
        trial.invocationValues = invocationValues;
        trial.operatorSearch = operatorSearch;
        return trial;
    }

    void requireUnsafe(Span site) const {
        if (!unsafeDepth) throw at(source, site, "LYF0002", "此原生操作必须写在 unsafe { ... } 内");
    }

    bool materializing() const { return variables.empty() && !probing && !inferredReturn && !symbols.typeQuery; }

    void requireValueOperation(Type type, ValueOperation operation, Span site) {
        auto support = symbols.valueSupport(type, operation);
        if (support.missing) throw at(source, site, "LYT0006", typeName(module, type) + "：" + *support.missing);
        if (operation == ValueOperation::Compare) {
            for (auto [owner, candidate] : support.overrides) if (owner == type) {
                const auto& method = symbols.declaration(symbols.callables[candidate]);
                refer({"compareTo", site}, method.file, method.name.span, EditorKind::Method);
            }
        }
        if (materializing()) {
            symbols.bindValueOperations(operation, support, source, site);
            for (auto [owner, candidate] : support.overrides) {
                const auto& method = symbols.declaration(symbols.callables[candidate]);
                fn.calls.push_back({method.file, method.name.span});
            }
        }
    }

    std::optional<ExprId> currentWorker() const { return workers.empty() ? std::nullopt : std::optional(workers.back().id); }
    bool inAsync() const {
        if (workers.empty()) return fn.syntax.isAsync;
        const auto& node = fn.syntax.expressions[workers.back().id].node;
        if (auto lambda = std::get_if<Lambda>(&node)) return lambda->isAsync;
        return std::holds_alternative<AsyncBlock>(node);
    }
    std::optional<Type> returnType() const {
        if (!workers.empty()) return workers.back().result;
        return inferredReturn ? std::nullopt : std::optional(fn.result);
    }

    std::string localKey(const Identifier& name) const {
        auto mark = source.hygieneAt(name.span);
        return mark ? "$macro" + std::to_string(mark) + ":" + name.text : name.text;
    }

    void declare(const Identifier& name, std::size_t slot, bool parameter = false) {
        if (!scopes.back().emplace(localKey(name), slot).second) throw at(source, name.span, "LYN0002", "名称已在此作用域声明：" + name.text);
        if (!name.text.starts_with('$')) {
            fn.locals[slot].declaration = name.span;
            fn.locals[slot].name = name.text;
            fn.locals[slot].parameter = parameter;
        }
    }

    void refer(const Identifier& name, std::size_t file, Span span, std::optional<EditorKind> kind = {}) {
        if (span.begin != span.end && !name.text.starts_with('$')) fn.references.push_back({{fn.syntax.file, name.span}, {file, span}, name.renameTarget, kind});
    }

    void referLocal(const Identifier& name, std::size_t slot) {
        if (auto declaration = fn.locals[slot].declaration) fn.references.push_back({{fn.syntax.file, name.span}, {fn.syntax.file, *declaration}, {}});
    }

    void indexReferences() {
        if (!editor || editor->probe) return;
        auto references = std::span(fn.references).subspan(indexedReferences);
        editor->references.insert(editor->references.end(), references.begin(), references.end());
        indexedReferences = fn.references.size();
        for (const auto& local : std::span(fn.locals).subspan(indexedLocals)) if (local.declaration) {
            auto kind = local.parameter ? EditorKind::Parameter : local.constant ? EditorKind::Constant : EditorKind::Variable;
            symbols.indexBinding(editor, fn.syntax.file, {local.name, *local.declaration}, kind, local.type, local.writable ? 0u : Readonly);
        }
        indexedLocals = fn.locals.size();
    }

    void indexType(Span span, std::string_view name, Type type) {
        if (!editor || editor->probe || source.origin || name == "_" || name.starts_with('$') || source.hygieneAt(span)) return;
        editor->inferredTypes.push_back({{fn.syntax.file, span}, typeName(module, type)});
    }

    Type readLocal(ExprId id, const Identifier& name, std::size_t slot) {
        referLocal(name, slot);
        auto& info = fn.expressions[id];
        if (auto constant = fn.locals[slot].constant) {
            info.constantRef = constant;
            return fn.locals[slot].type;
        }
        info.target = captureSlot(slot, name.span);
        info.narrowed.reset();
        if (auto fact = present.find(slot); fact != present.end()) info.narrowed = fact->second;
        return info.narrowed.value_or(fn.locals[slot].type);
    }

    std::optional<std::size_t> lookupLocal(const Identifier& name) const {
        if (name.moduleMember) return {};
        auto key = localKey(name);
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
            if (auto found = scope->find(key); found != scope->end()) return found->second;
        return {};
    }

    std::optional<std::size_t> stableLocal(ExprId id, Type::Kind kind) const {
        const auto* name = std::get_if<Identifier>(&fn.syntax.expressions[id].node);
        if (auto slot = name ? lookupLocal(*name) : std::nullopt; slot && !fn.locals[*slot].writable && !fn.locals[*slot].constant && fn.locals[*slot].passing == Passing::Value && fn.locals[*slot].type.kind == kind)
            return slot;
        return {};
    }

    Type inspectOriginal(ExprId id, Type::Kind kind, std::optional<Type> hint = {}) {
        auto slot = stableLocal(id, kind);
        if (!slot) return inspect(id, hint);
        auto fact = present.extract(*slot);
        auto type = inspect(id, hint);
        if (!fact.empty()) present.insert(std::move(fact));
        return type;
    }

    Type inspectOption(ExprId id, std::optional<Type> hint = {}) { return inspectOriginal(id, Type::Option, hint); }

    static Facts bothPaths(const Facts& left, const Facts& right) {
        Facts result;
        for (const auto& [slot, type] : left)
            if (auto match = right.find(slot); match != right.end() && match->second == type) result.emplace(slot, type);
        return result;
    }

    Facts conditionFacts(ExprId id, bool outcome) const {
        const auto& condition = fn.syntax.expressions[id].node;
        if (const auto* test = std::get_if<TypeOperation>(&condition); test && test->op == TypeOperator::Is && outcome) {
            auto slot = stableLocal(test->value, Type::Any);
            auto tested = fn.expressions[id].testedType;
            if (slot && tested && *tested != Type::Any) return {{*slot, tested}};
        }
        if (auto* unary = std::get_if<Unary>(&condition); unary && unary->op == Op::Not) return conditionFacts(unary->operand, !outcome);
        const auto* binary = std::get_if<Binary>(&condition);
        if (!binary) return {};
        if (binary->op == Op::And || binary->op == Op::Or) {
            auto required = binary->op == Op::And;
            auto left = conditionFacts(binary->left, required);
            auto right = conditionFacts(binary->right, outcome);
            left.merge(right);
            return outcome == required ? std::move(left) : bothPaths(left, conditionFacts(binary->left, outcome));
        }
        if (binary->op == Op::Eq || binary->op == Op::Ne) {
            auto empty = [&](ExprId expr) { return std::holds_alternative<EmptyOption>(fn.syntax.expressions[expr].node); };
            auto slot = empty(binary->left) ? stableLocal(binary->right, Type::Option) : empty(binary->right) ? stableLocal(binary->left, Type::Option) : std::nullopt;
            if (slot) return {{*slot, outcome == (binary->op == Op::Ne) ? std::optional(module.sumTypes[fn.locals[*slot].type.shape].success) : std::nullopt}};
        }
        return {};
    }

    bool implicitMember(const Identifier& name, bool call = false) const {
        if (receivers.empty() || name.moduleMember || source.hygieneAt(name.span)) return false;
        auto receiver = fn.locals[receivers.back().slot].type;
        if ((receiver.kind == Type::Enum || receiver.kind == Type::Record) &&
            (symbols.instanceMethods(receiver).contains(name.text) || symbols.instanceProperties(receiver).contains(name.text))) return true;
        if (receiver.kind == Type::Record) {
            auto owner = module.aggregates[receiver.shape].declaration;
            if (symbols.fields[owner].contains(name.text)) return true;
        }
        if (!receivers.back().lambda) return false;
        if (call) {
            if (symbols.builtinMember(receiver, name.text, true)) return true;
            auto traitMember = [&](const Trait& trait) {
                return findRequirement(trait, name.text) != trait.methods.end();
            };
            if (receiver.kind == Type::Dyn && traitMember(symbols.interfaceTrait(receiver))) return true;
            for (const auto& bound : symbols.contracts.constraints(receiver))
                if (!valueConstraint(bound) && traitMember(symbols.contracts.declaration(bound))) return true;
            for (auto operation : {ValueOperation::Equal, ValueOperation::Hash, ValueOperation::Compare})
                if (name.text == valueMethodName(operation) && !symbols.valueSupport(receiver, operation).missing) return true;
        } else {
            bool property = false;
            symbols.builtinProperties(receiver, name.text, [&](auto&&...) { property = true; });
            if (property) return true;
        }
        for (auto extension : symbols.visibleExtensions[fn.syntax.file]) {
            auto named = call ? symbols.extensionMethods[extension].contains(name.text) : symbols.extensionProperties[extension].contains(name.text);
            if (named && symbols.extensionTypes(extension, receiver)) return true;
        }
        return false;
    }

    void prepareReceivers() {
        auto hasLambda = std::ranges::any_of(fn.syntax.expressions, [](const auto& expression) { return std::holds_alternative<Lambda>(expression.node); });
        if (receivers.empty() && !hasLambda) return;
        implicitReceivers.resize(fn.syntax.expressions.size());
        for (ExprId id = 0; id < implicitReceivers.size(); ++id) {
            const auto& node = fn.syntax.expressions[id].node;
            const auto* name = std::get_if<Identifier>(&node);
            const auto* call = std::get_if<Call>(&node);
            if (call && !call->receiver && !call->function && !call->typeOwner) name = &call->name;
            if (name && (hasLambda ? !name->moduleMember && !source.hygieneAt(name->span) : implicitMember(*name, call != nullptr))) {
                auto site = name->span;
                implicitReceivers[id] = fn.syntax.expressions.size();
                fn.syntax.expressions.push_back({site, This{}});
            }
        }
        fn.expressions.resize(fn.syntax.expressions.size());
    }

    void prepareOperatorExpressions() {
        if (symbols.operators.empty()) return;
        auto append = [&](Span site, auto node) {
            auto id = fn.syntax.expressions.size();
            fn.syntax.expressions.push_back({site, std::move(node)});
            return id;
        };
        const auto size = fn.syntax.expressions.size();
        for (ExprId id = 0; id < size; ++id) {
            const auto& node = fn.syntax.expressions[id].node;
            if (const auto* expression = std::get_if<Binary>(&node); expression && assignment(expression->op)) {
                auto binary = *expression;
                auto indexed = std::get_if<Index>(&fn.syntax.expressions[binary.left].node);
                const bool setter = indexed && symbols.operators.contains(Operator::IndexSet);
                const bool compound = binary.op != Op::Set;
                if (!setter && (!compound || !symbols.operators.contains(binaryOperator(compoundOperator(binary.op))))) continue;
                auto& slots = assignmentExpressions[id];
                if (setter) {
                    auto index = *indexed;
                    slots.receiver = append(fn.syntax.expressions[index.receiver].span, SavedOperand{});
                    slots.setter = append(binary.site, SavedOperand{});
                    if (compound) {
                        slots.offset = append(fn.syntax.expressions[index.offset].span, SavedOperand{});
                        slots.getter = append(index.site, Index{slots.receiver, index.offset, index.site});
                        slots.updated = append(binary.site, SavedOperand{});
                    }
                }
                if (compound) {
                    slots.previous = append(fn.syntax.expressions[binary.left].span, SavedOperand{});
                    slots.calculation = append(binary.site, Binary{compoundOperator(binary.op), binary.site, slots.previous, binary.right});
                }
            } else if (const auto* call = std::get_if<Call>(&node); call && !call->function && !call->typeOwner && symbols.operators.contains(Operator::Invoke)) {
                invocationValues.emplace(id, call->receiver ? append(call->name.span, Member{*call->receiver, call->name}) : append(call->name.span, call->name));
            }
        }
        fn.expressions.resize(fn.syntax.expressions.size());
    }

    const Identifier* namespaceReceiver(ExprId id) const {
        auto name = std::get_if<Identifier>(&fn.syntax.expressions[id].node);
        return name && name->moduleAlias && !lookupLocal(*name) && !implicitMember(*name) && !genericParameter(fn.syntax, name->text) ? name : nullptr;
    }

    void referNamespace(const Identifier& name) {
        const auto anchor = *name.moduleAlias;
        refer(name, anchor.file, anchor.span, EditorKind::Module);
    }

    void requireExport(const Identifier& alias, const Identifier& member) {
        if (atEditorProbe(member)) {
            editor->probe->namespaceReceiver = true;
            throw EditorProbeFinished{};
        }
        referNamespace(alias);
        if (member.linked.empty()) {
            auto error = at(source, member.span, "LYN0003", "模块没有可用的公开声明：" + alias.text + '.' + member.text);
            if (symbols.parsed) noteInactiveDeclaration(error, symbols.sources, *symbols.parsed, alias.linked, member.text, true);
            throw error;
        }
    }

    void resolveNamespaceMember(ExprId id) {
        auto& node = fn.syntax.expressions[id].node;
        auto* member = std::get_if<Member>(&node);
        if (!member || !member->name.moduleMember) return;
        if (auto alias = namespaceReceiver(member->receiver)) {
            requireExport(*alias, member->name);
            auto name = std::move(member->name);
            node = std::move(name);
        } else member->name = Identifier{std::move(member->name.text), member->name.span};
    }

    void resolveQualifier(const TypeQualifier& qualifier) {
        if (!qualifier.moduleReceiver) return;
        auto alias = namespaceReceiver(*qualifier.moduleReceiver);
        if (!alias) throw at(source, qualifier.name.span, "LYT0003", "限定泛型类型需要未被遮蔽的模块别名");
        requireExport(*alias, qualifier.name);
    }

    void resolveReceiver(ExprId id) {
        auto& node = fn.syntax.expressions[id].node;
        if (id < implicitReceivers.size() && implicitReceivers[id]) {
            auto receiver = *implicitReceivers[id];
            if (auto* name = std::get_if<Identifier>(&node); name && !lookupLocal(*name) && implicitMember(*name)) node = Member{receiver, *name};
            else if (auto* call = std::get_if<Call>(&node); call && !call->receiver && !call->function && !call->typeOwner &&
                !lookupLocal(call->name) && implicitMember(call->name, true)) call->receiver = receiver;
        }
        if (auto* call = std::get_if<Call>(&node)) {
            if (call->typeOwner) resolveQualifier(*call->typeOwner);
            else if (call->receiver) {
                if (auto alias = namespaceReceiver(*call->receiver); call->name.moduleMember && alias) {
                    requireExport(*alias, call->name);
                    call->receiver.reset();
                } else {
                    if (call->name.moduleMember) call->name = Identifier{std::move(call->name.text), call->name.span};
                    resolveNamespaceMember(*call->receiver);
                    auto* name = std::get_if<Identifier>(&fn.syntax.expressions[*call->receiver].node);
                    if (name && (!source.typeReferenceAt(name->span).empty() || (!lookupLocal(*name) && !implicitMember(*name)))) {
                        const auto& key = linkedName(*name);
                        auto builtin = symbols.attachedBuiltinMethods(key);
                        if (genericParameter(fn.syntax, name->text) || symbols.records.contains(key) || symbols.enums.contains(key) ||
                            symbols.aliases.contains(key) || (builtin && builtin->contains(call->name.text))) {
                            call->typeOwner = TypeQualifier{*name};
                            call->receiver.reset();
                        }
                    }
                }
            }
        } else if (auto* member = std::get_if<Member>(&node)) {
            resolveNamespaceMember(member->receiver);
            resolveNamespaceMember(id);
        } else if (auto* member = std::get_if<QualifiedMember>(&node)) resolveQualifier(member->owner);
    }

    void enterFunction() {
        scopes.emplace_back();
        for (std::size_t index = fn.syntax.hasReceiver; index < fn.syntax.parameters.size(); ++index) declare(fn.syntax.parameters[index].name, index, true);
        if (fn.syntax.foreignSymbol) return;
        if (fn.syntax.hasReceiver) receivers.push_back({0});
        if (fn.syntax.initializer) {
            receivers.push_back({fn.locals.size()});
            fn.locals.push_back({fn.result, false});
        }
        prepareOperatorExpressions();
        prepareReceivers();
    }

    void run() {
        enterFunction();
        if (fn.syntax.foreignSymbol) return;
        if (fn.syntax.initializer) {
            visit(fn.syntax.body, {}, true);
            checkInitialization(fn, module.aggregates[fn.result.shape], source);
        } else visit(fn.syntax.body, fn.result);
        indexReferences();
    }

    Type inferResult() {
        ValueJoin values{this};
        inferredReturn = &values;
        enterFunction();
        yield(fn.syntax.body, {}, false, &values);
        return joinType(values).value_or(Type::Unit);
    }

    Type visit(ExprId id, std::optional<Type> expected = {}, bool discard = false) {
        auto type = inspect(id, expected, discard);
        type = fit(id, type, expected);
        if (discard && reachable && !probing && !inferredReturn && (type.kind == Type::Task || type.kind == Type::Result)) {
            const auto& [site, node, configuration] = fn.syntax.expressions[id];
            const auto* task = std::get_if<TaskOp>(&node);
            const auto* block = std::get_if<AsyncBlock>(&node);
            if (!(task && task->spawn) && !(block && block->kind == AsyncBlock::Parallel)) {
                auto warning = at(source, site, "LYW0001", "丢弃了 " + typeName(module, type) + " 的结果");
                warning.hint = type.kind == Type::Task ? "等待任务完成，或用 val _ = ... 明确忽略它。" : "处理 Result，或用 val _ = ... 明确忽略它。";
                module.warnings.push_back(std::move(warning));
            }
        }
        return type;
    }

    ValueJoin* collecting(ExprId id) const {
        return collectingTail && collectingTail->first == id ? collectingTail->second : nullptr;
    }

    bool branchJoin(ExprId id) const {
        const auto& node = fn.syntax.expressions[id].node;
        if (const auto* match = std::get_if<Match>(&node)) return match->optional == OptionalForm::None;
        return std::holds_alternative<Conditional>(node) || std::holds_alternative<Attempt>(node) || std::holds_alternative<Select>(node);
    }

    Type yield(ExprId id, std::optional<Type> expected, bool discard, ValueJoin* values) {
        if (!values || discard) return visit(id, expected, discard);
        const auto& [site, node, configuration] = fn.syntax.expressions[id];
        if (branchJoin(id) || std::holds_alternative<Block>(node) || std::holds_alternative<UnsafeBlock>(node)) {
            auto previous = std::exchange(collectingTail, std::pair{id, values});
            auto result = visit(id);
            collectingTail = previous;
            return result;
        }
        if (std::holds_alternative<IntegerLiteral>(node) || (std::holds_alternative<RealLiteral>(node) && !std::get<RealLiteral>(node).width)) {
            values->numbers.push_back(id);
            return Type::Unit;
        }
        auto requireContext = [&](const char* code, const char* reason) {
            if (!values->missingContext) values->missingContext = at(source, site, code, reason);
            return Type{Type::Unit};
        };
        if (untypedOption(id)) {
            values->nullable |= std::holds_alternative<EmptyOption>(node);
            return requireContext("LYT0010", "None/null 需要明确的 Option 目标类型");
        }
        if (const auto* call = std::get_if<Call>(&node); call && !call->receiver && !call->function && !call->typeOwner && !lookupLocal(call->name) && !implicitMember(call->name)) {
            auto name = linkedName(call->name);
            if (name == "Ok" || name == "Err") return requireContext("LYT0010", "Ok/Err 需要明确的 Result 目标类型");
        }
        if (const auto* items = std::get_if<ListLiteral>(&node); items && items->elements.empty())
            return requireContext("LYT0014", "空列表需要明确的 List<T> 目标类型");
        if (const auto* lambda = std::get_if<Lambda>(&node); lambda && (lambda->implicit || std::ranges::any_of(lambda->parameters, [](const auto& param) { return !param.type; })))
            return requireContext("LYT0015", "无法推断 lambda 形参类型，需要明确的函数目标类型");
        auto type = visit(id);
        if (type != Type::Never) values->types.emplace_back(type, site);
        return type;
    }

    std::optional<Type> joinType(const ValueJoin& values) {
        std::optional<Type> result;
        for (auto [type, site] : values.types) if (type.kind == Type::Option && (!result || module.sumTypes[type.shape].success == *result)) result = type;
        for (auto [type, site] : values.types) {
            if (!result) result = type;
            else if (*result == type) {
                if (result->shape != type.shape) result = type.canonical();
            }
            else {
                if (result->kind == Type::Option && module.sumTypes[result->shape].success == type) {
                    if (module.sumTypes[result->shape].success.shape != type.shape) result = result->canonical();
                    continue;
                }
                if (auto common = commonInteger(*result, type)) result = *common;
                else if (result->kind == Type::Real && type.kind == Type::Real) result = number(Type::Real, std::max(numberWidth(*result), numberWidth(type)));
                else if (result->kind == Type::Exception && type.kind == Type::Exception) result = Type::Exception;
                else throw mismatch(module, source, site, *result, type);
            }
        }
        if (!values.numbers.empty()) {
            auto real = std::ranges::any_of(values.numbers, [&](auto id) { return std::holds_alternative<RealLiteral>(fn.syntax.expressions[id].node); });
            Type fallback = real ? Type::Real : Type::Int;
            if (!result) result = fallback;
            auto target = result->kind == Type::Option ? module.sumTypes[result->shape].success : *result;
            auto fits = [&](Type candidate) {
                return std::ranges::all_of(values.numbers, [&](auto id) {
                    const auto& node = fn.syntax.expressions[id].node;
                    if (const auto* literal = std::get_if<IntegerLiteral>(&node)) return represents(candidate, *literal);
                    return false;
                });
            };
            if (!(target.kind == Type::Real || (!real && integerType(target))))
                throw mismatch(module, source, fn.syntax.expressions[values.numbers.front()].span, *result, fallback);
            if (!values.types.empty() && result->kind != Type::Option && integerType(target) && !fits(target)) {
                for (auto width : {16U, 32U, 64U}) {
                    auto candidate = number(target.kind, width);
                    if (!losslessNumber(target, candidate) || !fits(candidate)) candidate = number(Type::Int, width);
                    if (losslessNumber(target, candidate) && fits(candidate)) { result = candidate; break; }
                }
            }
        }
        if (!result && values.missingContext) throw *values.missingContext;
        if (values.nullable && result && result->kind != Type::Option) result = symbols.sum(Type::Option, *result);
        return result;
    }

    template<class Collect>
    std::optional<Type> probeValues(Span site, Collect collect) {
        std::optional<std::string> annotation;
        {
            Symbols::TypeTrial transaction{symbols};
            auto body = fn;
            auto probe = trial(body);
            ValueJoin values{&probe};
            collect(probe, values);
            if (auto type = probe.joinType(values)) annotation = typeName(module, *type, true);
        }
        return annotation ? std::optional(symbols.resolve(fn.syntax, {*annotation, site}, variables)) : std::nullopt;
    }

    std::optional<Type> probeJoin(ExprId id, bool returns = false) {
        return probeValues(fn.syntax.expressions[id].span, [&](Checker& probe, ValueJoin& values) {
            if (returns) probe.workers.back().returns = &values;
            probe.yield(id, {}, false, &values);
        });
    }

    Type inspect(ExprId id, std::optional<Type> hint, bool discard = false) {
        const auto& expr = fn.syntax.expressions[id];
        std::optional<OperatorSearch> search;
        OperatorSearch::Scope restore{operatorSearch};
        if (!symbols.operators.empty()) {
            auto binary = std::get_if<Binary>(&expr.node);
            bool chain = (binary && overloadableBinary(binary->op)) || std::holds_alternative<Unary>(expr.node) ||
                std::holds_alternative<RangeValue>(expr.node) || std::holds_alternative<Index>(expr.node);
            // Share choices across trials within an operator chain. Other expressions can introduce a new inference scope.
            if (!chain) operatorSearch = nullptr;
            else if (!operatorSearch || operatorSearch->facts != present || operatorSearch->reachable != reachable)
                operatorSearch = &search.emplace(present, reachable);
        }
        if (!hint && !discard && !collecting(id) && branchJoin(id)) hint = probeJoin(id);
        resolveReceiver(id);
        auto type = std::visit([&](const auto& node) { return infer(id, node, hint, discard); }, expr.node);
        if (const auto* call = std::get_if<Call>(&expr.node); call && fn.expressions[id].callee != Callee::Function)
            rejectReferenceArguments(*call);
        if (observedExpressions && id < observedExpressions->size()) (*observedExpressions)[id] = true;
        auto& info = fn.expressions[id];
        if (reachable && materializing() && std::ranges::none_of(workers, &WorkerScope::compileTime)) info.runtimeSite = true;
        return info.type = type;
    }

    ErrorDisplay displayError(Type type, Span site, bool requireMessage, bool useMethod = true) {
        if (type == Type::String || type == Type::Error) return {};
        auto hasMessage = [](const RequiredMethod& shape) {
            return shape.parameters.empty() && !shape.asynchronous && shape.result == Type::String;
        };
        if (useMethod) {
            if (auto method = symbols.boundMember(type, "message", source, site); method && hasMessage(method->shape)) return {};
            if (auto selected = symbols.shapedMethod(type, "message", source, hasMessage)) {
                if (!materializing()) return {};
                const auto& item = symbols.callables[selected->first];
                return {item.generic ? symbols.instantiate(selected->first, symbols.instanceArguments(type), source, site) : item.target, {}};
            }
        }
        auto name = typeName(module, type);
        if (requireMessage) throw at(source, site, "LYE0003", name + " 不能提升为 Error：需要可见的同步实例方法 fn message(): String");
        return {{}, std::move(name)};
    }

    Type fit(ExprId id, Type type, std::optional<Type> expected) {
        auto& info = fn.expressions[id];
        if (expected && type != *expected && type != Type::Never) {
            auto site = fn.syntax.expressions[id].span;
            auto exceptionUpcast = type.kind == Type::Exception && *expected == Type::Exception;
            if (*expected == Type::Error) info.errorPromotion = displayError(type, site, true);
            else if (*expected != Type::Any && !exceptionUpcast && !losslessNumber(type, *expected) && (expected->kind != Type::Option || module.sumTypes[expected->shape].success != type)) {
                info.conversion = directConversion(symbols.conversions, module, symbols.sources, type, *expected, source, site, !probing);
                if (!info.conversion) throw mismatch(module, source, site, *expected, type);
            }
            info.sourceType = type;
        }
        if (expected && type != Type::Never) type = *expected;
        return info.type = type;
    }

    Type fitArgument(ExprId id, Type actual, std::optional<Type> expected, bool spread) {
        if (spread && expected && actual != *expected && actual.kind == Type::List && module.listElements[expected->shape] == Type::Any) {
            fn.expressions[id].boxedSpread = true;
            return actual;
        }
        return fit(id, actual, expected);
    }

    Type infer(ExprId id, const TypeOperation& operation, auto, bool) {
        auto target = symbols.resolve(fn.syntax, operation.type, variables);
        auto actual = operation.op == TypeOperator::InterfaceCast ? visit(operation.value) : inspectOriginal(operation.value, Type::Any);
        if (actual == Type::Never) return actual;
        fn.expressions[id].testedType = target;
        if (operation.op == TypeOperator::InterfaceCast) {
            if (target.kind != Type::Dyn) throw at(source, operation.type.span, "LYT0021", "as dyn 需要一个非可空的接口类型");
            if (actual == target) return target;
            const auto shape = module.dynamicTypes[target.shape];
            const auto& trait = module.traits[shape.trait];
            for (std::size_t slot = 0; slot < shape.bindings.size(); ++slot) {
                const auto& member = trait.associated[slot].text;
                auto provided = symbols.associatedType(actual, member, source, operation.site);
                if (!provided || *provided != shape.bindings[slot]) {
                    auto expected = typeName(module, shape.bindings[slot]);
                    auto reason = provided ? "实际是 " + typeName(module, *provided) : "没有可见的关联类型";
                    throw at(source, operation.type.span, "LYG0007", "关联类型 " + member + " 需要 " + expected + "，" + reason);
                }
            }
            Bound bound{0, trait.name};
            symbols.requireBounds({&bound, 1}, fn.syntax.file, {&actual, 1}, source, operation.site);
            if (materializing() && functionIndex) {
                fn.expressions[id].target = module.dynamicCasts.size();
                module.dynamicCasts.push_back({*functionIndex, id, actual, target, operation.site});
            }
            return target;
        }
        if (actual != Type::Any) throw at(source, operation.site, "LYT0021", "is 与 as? 需要 Any 值，实际是 " + typeName(module, actual));
        return operation.op == TypeOperator::Is ? Type{Type::Bool} : symbols.sum(Type::Option, target);
    }

    std::optional<Type> numericHint(std::optional<Type> type) const {
        if (type && type->kind == Type::Option) type = module.sumTypes[type->shape].success;
        return type && numericType(*type) ? type : std::nullopt;
    }

    void checkIntegerLiteral(Span span, Type type, IntegerLiteral literal) const {
        if (!represents(type, literal)) throw at(source, span, "LYL0002", "整数字面量超出 " + numberName(type) + " 的范围");
    }

    Type infer(ExprId id, IntegerLiteral literal, std::optional<Type> expected, bool) {
        auto type = numericHint(expected).value_or(Type::Int);
        if (type.kind == Type::Real) {
            double magnitude = numberWidth(type) == 32 ? static_cast<double>(static_cast<float>(literal.magnitude)) : static_cast<double>(literal.magnitude);
            fn.expressions[id].realLiteral = literal.negative ? -magnitude : magnitude;
        } else checkIntegerLiteral(fn.syntax.expressions[id].span, type, literal);
        return type;
    }

    Type infer(ExprId id, const RealLiteral& literal, std::optional<Type> expected, bool) {
        auto target = numericHint(expected);
        auto width = literal.width.value_or(target && target->kind == Type::Real ? numberWidth(*target) : 64);
        auto type = number(Type::Real, width);
        const auto* start = literal.digits.data();
        const auto* end = start + literal.digits.size();
        auto parse = [&](auto real) {
            auto [stopped, error] = std::from_chars(start, end, real);
            if (error != std::errc{} || stopped != end) {
                auto message = error == std::errc::result_out_of_range ? "浮点字面量超出 " + numberName(type) + " 的范围" : "无效的浮点字面量";
                throw at(source, fn.syntax.expressions[id].span, "LYL0002", message);
            }
            return static_cast<double>(real);
        };
        fn.expressions[id].realLiteral = width == 32 ? parse(float{}) : parse(double{});
        return type;
    }
    Type infer(ExprId, bool, auto, bool) { return Type::Bool; }
    Type infer(ExprId, const StringLiteral&, auto, bool) { return Type::String; }
    Type infer(ExprId, const BytesLiteral&, auto, bool) { return Type::Bytes; }
    Type infer(ExprId id, const EmbedExpression& embed, std::optional<Type> expected, bool) {
        auto site = fn.syntax.expressions[id].span;
        if (!embed.data) throw at(source, site, "LYEM0001", "#embed 需要包清单 lyra.json");
        if (embed.data->directory) {
            if (expected && expected->kind == Type::Record &&
                module.aggregates[expected->id].syntax.name.text == "$std/fs::EmbeddedFileSystem") return *expected;
            throw at(source, site, "LYEM0003", "嵌入目录的常量类型必须是 std.fs.EmbeddedFileSystem");
        }
        if (expected == Type::Bytes) return Type::Bytes;
        if (expected != Type::String) throw at(source, site, "LYEM0003", "嵌入文件的常量类型必须是 Bytes 或 String");
        const auto& text = *embed.data->bytes;
        if (!utf8::valid(text.data(), text.size()))
            throw at(source, embed.path.span, "LYEM0003", "嵌入为 String 的资源必须是有效的 UTF-8：" + embed.path.text);
        return Type::String;
    }
    Type infer(ExprId, CharLiteral, auto, bool) { return Type::Char; }

    Type infer(ExprId id, const DisplayValue& display, auto, bool) {
        auto type = visit(display.value);
        if (type == Type::Never) return type;
        if (builtInDisplay(type)) return Type::String;
        if (type.kind == Type::Variable) {
            if (auto method = symbols.boundMember(type, "toString", source, fn.syntax.expressions[id].span); method && method->shape.parameters.empty() && !method->shape.asynchronous && method->shape.result == Type::String) return Type::String;
        } else if (type.kind == Type::Record) {
            const auto& record = module.aggregates[type.shape];
            if (auto found = symbols.shapedMethod(type, "toString", source, [](const auto& shape) {
                return shape.parameters.empty() && !shape.asynchronous && shape.result == Type::String;
            })) {
                const auto& method = symbols.callables[found->first];
                const auto& syntax = symbols.declaration(method);
                if (materializing()) fn.expressions[id].target = method.generic ? symbols.instantiate(found->first, record.arguments, source, syntax.name.span) : method.target;
                return Type::String;
            }
        }
        auto error = at(source, fn.syntax.expressions[display.value].span, "LYT0016", typeName(module, type) + " 未满足 Display，无法用于字符串插值");
        error.hint = "提供可见的同步实例方法 fn toString(): String，或在插值中显式转换。";
        throw error;
    }

    Type infer(ExprId, const TextTemplate& text, auto, bool) {
        bool exits = false;
        for (auto part : text.parts) exits |= visit(part, Type::String) == Type::Never;
        return exits ? Type::Never : Type::String;
    }

    Type infer(ExprId, const Raise& raise, auto, bool) {
        if (raise.value) visit(*raise.value, Type::Exception);
        else if (catchOwners.empty() || catchOwners.back() != currentWorker()) throw at(source, raise.site, "LYE0001", "单独的 throw 只可在当前执行体的 catch 中重抛");
        return Type::Never;
    }

    Type infer(ExprId id, const Attempt& attempt, std::optional<Type> expected, bool discard) {
        auto entry = present;
        auto* values = collecting(id);
        auto result = yield(attempt.body, discard ? std::nullopt : expected, discard, values);
        auto exits = result == Type::Never ? std::optional<Facts>{} : std::optional(present);
        std::set<Type> covered;
        for (const auto& arm : attempt.arms) {
            present = entry;
            scopes.emplace_back();
            auto type = arm.binding ? symbols.resolve(fn.syntax, arm.binding->type, variables) : Type{Type::Exception};
            if (type.kind != Type::Exception) throw at(source, arm.binding->type.span, "LYE0002", "catch 需要 Exception 或其具名子类型");
            if (covered.contains(Type::Exception) || covered.contains(type)) throw at(source, arm.site, "LYE0002", "此 catch 已被前面的无过滤捕获覆盖");
            if (!arm.guard) covered.insert(type);
            std::optional<std::size_t> local;
            if (arm.binding) {
                if (type.id >= firstDeclaredException) {
                    const auto& declaration = module.exceptions[type.id - firstDeclaredException];
                    refer(arm.binding->type, declaration.file, declaration.name.span);
                }
                local = fn.locals.size();
                fn.locals.push_back({type, false, currentWorker()});
                declare(arm.binding->name, *local);
            }
            fn.expressions[id].catches.push_back({type, local});
            catchOwners.push_back(currentWorker());
            bool reaches = !arm.guard || visit(*arm.guard, Type::Bool) != Type::Never;
            if (arm.guard && reaches) {
                auto facts = conditionFacts(*arm.guard, true);
                present.insert(facts.begin(), facts.end());
            }
            auto recovered = yield(arm.body, discard || !reaches ? std::nullopt : expected, discard || !reaches, values);
            catchOwners.pop_back();
            scopes.pop_back();
            if (reaches && recovered != Type::Never) {
                if (result == Type::Never) result = recovered;
                exits = exits ? bothPaths(*exits, present) : present;
            }
        }
        present = exits.value_or(std::move(entry));
        return result != Type::Never && discard ? Type{Type::Unit} : result;
    }

    Type infer(ExprId id, const ListLiteral& literal, std::optional<Type> expected, bool) {
        if (expected && expected->kind == Type::Option) expected = module.sumTypes[expected->shape].success;
        std::optional<Type> element;
        if (expected && expected->kind == Type::List) element = module.listElements[expected->shape];
        if (!element && !literal.elements.empty()) {
            element = probeValues(fn.syntax.expressions[id].span, [&](Checker& probe, ValueJoin& values) {
                for (auto item : literal.elements) if (probe.yield(item, {}, false, &values) == Type::Never) break;
            });
        }
        bool exits = false;
        for (auto item : literal.elements) {
            auto value = visit(item, element);
            if (value == Type::Never) exits = true;
        }
        if (exits) return Type::Never;
        if (!element) throw at(source, fn.syntax.expressions[id].span, "LYT0014", "空列表需要明确的 List<T> 目标类型");
        return symbols.list(*element);
    }

    Type infer(ExprId id, const Index& index, std::optional<Type> expected, bool) {
        if (auto type = overloadedOperator(id, Operator::Index, {{"[]", index.site}, {{{}, index.offset}}, index.receiver}, expected,
                [&](Checker& checker) { return checker.builtinIndex(index); })) return *type;
        return builtinIndex(index);
    }

    Type builtinIndex(const Index& index) {
        auto owner = visit(index.receiver);
        auto offset = visit(index.offset, Type::Int);
        if (owner == Type::Never || offset == Type::Never) return Type::Never;
        if (owner == Type::String) return Type::Char;
        if (owner == Type::Bytes) return number(Type::UInt, 8);
        if (owner.kind != Type::List && owner.kind != Type::FrozenList) throw at(source, index.site, "LYT0014", "下标需要 List、FrozenList、String 或 Bytes，实际是 " + typeName(module, owner));
        return module.listElements[owner.shape];
    }

    Type infer(ExprId id, const EmptyOption&, std::optional<Type> expected, bool) {
        if (!expected || expected->kind != Type::Option) throw at(source, fn.syntax.expressions[id].span, "LYT0010", "None/null 需要明确的 Option 目标类型");
        return *expected;
    }

    Type infer(ExprId id, const Propagate& propagation, std::optional<Type> expected, bool) {
        std::optional<Type> hint;
        auto target = returnType();
        if (!target) {
            if (workers.empty()) throw at(source, propagation.site, "LYT0013", "请给函数标注 Option 或 Result 的返回类型以使用 ?");
            const auto& node = fn.syntax.expressions[workers.back().id].node;
            if (std::holds_alternative<Lambda>(node)) throw at(source, propagation.site, "LYT0013", "请给 lambda 标注 Option 或 Result 的返回类型以使用 ?");
            auto group = std::get_if<AsyncBlock>(&node);
            throw at(source, propagation.site, "LYT0013", group && group->kind == AsyncBlock::Group ? "请给 taskGroup 块明确的 Option 或 Result 目标类型以使用 ?" : "请给任务块明确的 Task<Option<T>> 或 Task<Result<T,E>> 目标类型以使用 ?");
        }
        if (expected && (target->kind == Type::Option || target->kind == Type::Result)) hint = symbols.sum(target->kind, *expected, module.sumTypes[target->shape].failure);
        auto operand = inspectOption(propagation.operand, hint);
        if (operand == Type::Never) return operand;
        if (operand.kind != Type::Option && operand.kind != Type::Result) throw at(source, propagation.site, "LYT0013", "? 需要 Option 或 Result，实际是 " + typeName(module, operand));
        if (operand.kind == Type::Result && target->kind == Type::Result) {
            const auto& from = module.sumTypes[operand.shape];
            auto to = module.sumTypes[target->shape].failure;
            if (from.failure == to) return from.success;
            auto& info = fn.expressions[id];
            auto input = from.failure, success = from.success;
            if (to == Type::Error) {
                info.errorDisplay = displayError(input, propagation.site, true);
                return success;
            }
            info.errorConversion = directConversion(symbols.conversions, module, symbols.sources, input, to, source, propagation.site, !probing);
            if (info.errorConversion) {
                info.errorDisplay = displayError(input, propagation.site, false, false);
                return success;
            }
        }
        if (target->kind != operand.kind || (operand.kind == Type::Result && module.sumTypes[target->shape].failure != module.sumTypes[operand.shape].failure)) {
            throw at(source, propagation.site, "LYT0013", "? 无法将 " + typeName(module, operand) + " 的失败传播到 " + typeName(module, *target));
        }
        return module.sumTypes[operand.shape].success;
    }

    bool untypedOption(ExprId id) const {
        const auto& node = fn.syntax.expressions[id].node;
        if (std::holds_alternative<EmptyOption>(node)) return true;
        const auto* call = std::get_if<Call>(&node);
        return call && !call->receiver && !call->function && !call->typeOwner && linkedName(call->name) == "Some" &&
            !lookupLocal(call->name) && !implicitMember(call->name) && call->arguments.size() == 1 && untypedOption(call->arguments.front().value);
    }

    bool needsArgumentHint(ExprId id) const {
        if (untypedOption(id)) return true;
        const auto& node = fn.syntax.expressions[id].node;
        if (auto* literal = std::get_if<ListLiteral>(&node)) return literal->elements.empty();
        auto genericEnum = [&](ExprId receiver) {
            const auto* name = enumNamespace(receiver);
            return name && !symbols.enumDeclarations[symbols.enums.at(linkedName(*name))].typeParameters.empty();
        };
        if (const auto* member = std::get_if<Member>(&node)) return genericEnum(member->receiver);
        if (const auto* call = std::get_if<Call>(&node); call && call->receiver && call->arguments.empty()) return genericEnum(*call->receiver);
        return std::holds_alternative<Lambda>(node);
    }

    CheckedPattern sumPattern(const Pattern& pattern, Type subject, SumTag tag) {
        if (subject.kind != (optionTag(tag) ? Type::Option : Type::Result))
            throw at(source, pattern.span, "LYT0011", std::string(tagName(tag)) + " 不能匹配 " + typeName(module, subject));
        if (tag == SumTag::None) return {PatternConstructor(tag)};
        const auto& fields = module.sumTypes[subject.shape];
        auto payload = successTag(tag) ? fields.success : fields.failure;
        return {PatternConstructor(tag), {checkPattern(pattern.parts.front(), payload)}};
    }

    CheckedPattern variantPattern(const Pattern& pattern, Type subject, const PatternName& name, std::size_t index) {
        const auto& syntax = module.enums[subject.shape].syntax;
        refer(name.name, syntax.file, syntax.cases[index].name.span);
        if (name.owner) refer(*name.owner, syntax.file, syntax.name.span);
        const auto& item = module.enums[subject.shape];
        const auto& entry = item.syntax.cases[index];
        const auto& fields = item.payloads[index];
        if (pattern.parts.size() != fields.size()) throw at(source, pattern.span, "LYT0011", name.name.text + " 模式需要 " + std::to_string(fields.size()) + " 个载荷模式");
        CheckedPattern result{PatternConstructor(VariantTag{subject.id, static_cast<unsigned>(index)}), std::vector<CheckedPattern>(fields.size())};
        if (!name.labels) return result;
        std::vector<ParameterShape> parameters;
        for (const auto& field : entry.fields) parameters.push_back({field.name ? std::string_view(field.name->text) : std::string_view{}, false, false});
        std::vector<ArgumentShape> shapes;
        for (std::size_t part = 0; part < pattern.parts.size(); ++part) {
            const auto& label = (*name.labels)[part];
            shapes.push_back({label ? std::optional<std::string_view>(label->text) : std::nullopt, false, label ? label->span : pattern.parts[part].span});
        }
        auto plan = bindArguments(parameters, shapes, source, name.name.span, name.name.text);
        for (std::size_t part = 0; part < pattern.parts.size(); ++part) {
            auto slot = plan.explicitSlots[part].index;
            result.parts[slot] = checkPattern(pattern.parts[part], fields[slot]);
        }
        return result;
    }

    CheckedPattern namedPattern(const Pattern& pattern, Type subject, const PatternName& named) {
        const auto& name = named.name;
        if (named.module) {
            if (!named.module->moduleAlias) throw at(source, named.module->span, "LYN0003", "找不到模式中的模块别名：" + named.module->text);
            requireExport(*named.module, named.owner ? *named.owner : name);
        }
        if (named.owner) {
            auto owner = symbols.enums.find(linkedName(*named.owner));
            if (owner == symbols.enums.end()) throw at(source, named.owner->span, "LYT0011", "分支模式需要可见的 enum：" + named.owner->text);
            if (subject.kind != Type::Enum || module.enums[subject.shape].declaration != owner->second)
                throw at(source, named.owner->span, "LYT0011", named.owner->text + " 不能匹配 " + typeName(module, subject));
            return variantPattern(pattern, subject, named, variantIndex(owner->second, name));
        }
        if (!named.module && (!named.escaped || named.labels)) {
            if (subject.kind == Type::Enum) {
                const auto& variants = symbols.variants[module.enums[subject.shape].declaration];
                if (auto found = variants.find(name.text); found != variants.end()) return variantPattern(pattern, subject, named, found->second);
            }
            if (!named.escaped) if (auto tag = sumTag(name.text)) {
                auto count = *tag == SumTag::None ? 0u : 1u;
                if (pattern.parts.size() != count || (*tag == SumTag::None && named.labels) || (count && named.labels && named.labels->front()))
                    throw at(source, pattern.span, "LYT0011", name.text + (count ? " 模式需要一个位置载荷" : " 模式不接收载荷"));
                return sumPattern(pattern, subject, *tag);
            }
        }
        if (named.labels) {
            auto found = symbols.records.find(linkedName(name));
            if (found == symbols.records.end())
                throw at(source, name.span, "LYT0011", "此模式需要可见的 struct、class 或匹配类型的枚举分支：" + name.text);
            if (subject.kind != Type::Record || module.aggregates[subject.shape].declaration != found->second)
                throw at(source, name.span, "LYT0011", name.text + " 不能匹配 " + typeName(module, subject));
            const auto& owner = module.aggregates[subject.shape];
            refer(name, owner.syntax.file, owner.syntax.name.span);
            auto constructor = owner.syntax.reference ? PatternConstructor(PatternClass{subject.id}) : PatternConstructor(PatternProduct{});
            CheckedPattern result{std::move(constructor), std::vector<CheckedPattern>(owner.fields.size())};
            std::vector<bool> used(owner.fields.size());
            for (std::size_t index = 0; index < named.labels->size(); ++index) {
                const auto& field = (*named.labels)[index];
                if (!field) throw at(source, pattern.parts[index].span, "LYT0011", "struct 解构需要字段名");
                auto slot = memberIndex(subject, *field, symbols.fields);
                if (used[slot]) throw at(source, field->span, "LYN0002", "解构模式重复指定字段：" + field->text);
                used[slot] = true;
                visible(owner.syntax.file, owner.syntax.fields[slot].isPublic, *field);
                refer(*field, owner.syntax.file, owner.syntax.fields[slot].name.span);
                result.parts[slot] = checkPattern(pattern.parts[index], owner.fields[slot]);
            }
            return result;
        }
        if (!named.escaped || named.module) {
            if (auto slot = lookupLocal(name); slot && fn.locals[*slot].constant) {
                auto type = fn.locals[*slot].type;
                if (subject != type) throw mismatch(module, source, pattern.span, subject, type);
                requireValueOperation(type, ValueOperation::Equal, pattern.span);
                referLocal(name, *slot);
                return {PatternConstant{*fn.locals[*slot].constant, type}};
            }
            auto candidates = symbols.visibleFunctions(source, name);
            for (auto candidate : candidates) {
                const auto& declaration = symbols.declaration(symbols.callables[candidate]);
                if (declaration.constant != ConstKind::Value) continue;
                auto target = symbols.callables[candidate].target;
                auto type = module.functions[target].result;
                if (subject != type) throw mismatch(module, source, pattern.span, subject, type);
                requireValueOperation(type, ValueOperation::Equal, pattern.span);
                refer(name, declaration.file, declaration.name.span);
                return {PatternConstant{{ConstantUse::Global, target}, type}};
            }
        }
        if (!named.escaped && !named.module && subject.kind == Type::Enum && !probing && !inferredReturn &&
            name.text.size() >= 3 && name.text.front() >= 'A' && name.text.front() <= 'Z') {
            auto closeTo = [&](std::string_view candidate) {
                std::string_view written = name.text;
                auto prefix = std::mismatch(written.begin(), written.end(), candidate.begin(), candidate.end()).first - written.begin();
                written.remove_prefix(prefix);
                candidate.remove_prefix(prefix);
                if (written.size() == candidate.size()) {
                    return (!written.empty() && written.substr(1) == candidate.substr(1)) ||
                        (written.size() >= 2 && written[0] == candidate[1] && written[1] == candidate[0] && written.substr(2) == candidate.substr(2));
                }
                if (written.size() < candidate.size()) std::swap(written, candidate);
                return written.substr(1) == candidate;
            };
            const auto& variants = module.enums[subject.shape].syntax.cases;
            if (auto nearby = std::ranges::find_if(variants, [&](const auto& variant) { return closeTo(variant.name.text); }); nearby != variants.end()) {
                auto warning = at(source, name.span, "LYW0003", name.text + " 会绑定任意值；你是否想匹配分支 " + nearby->name.text + "？");
                warning.hint = "如果有意绑定，可写成 `" + name.text + "`。";
                module.warnings.push_back(std::move(warning));
            }
        }
        auto slot = fn.locals.size();
        fn.locals.push_back({subject, false, currentWorker()});
        declare(name, slot);
        return {PatternSlot{slot}};
    }

    void remapPatternSlots(CheckedPattern& pattern, const std::unordered_map<std::size_t, std::size_t>& slots) {
        if (auto* slot = std::get_if<PatternSlot>(&pattern.node)) slot->local = slots.at(slot->local);
        if (auto* rest = std::get_if<PatternListRest>(&pattern.node)) rest->local = slots.at(rest->local);
        for (auto& part : pattern.parts) remapPatternSlots(part, slots);
    }

    CheckedPattern alternativesPattern(const Pattern& pattern, Type subject) {
        std::vector<CheckedPattern> checked;
        std::vector<Names> bindings;
        for (const auto& alternative : pattern.parts) {
            scopes.emplace_back();
            checked.push_back(checkPattern(alternative, subject));
            bindings.push_back(std::move(scopes.back()));
            scopes.pop_back();
        }
        const auto& canonical = bindings.front();
        for (std::size_t index = 1; index < bindings.size(); ++index) {
            if (bindings[index].size() != canonical.size())
                throw at(source, pattern.parts[index].span, "LYT0011", "OR 模式的每个分支必须绑定相同名称和类型");
            for (const auto& [name, slot] : canonical) {
                auto found = bindings[index].find(name);
                if (found == bindings[index].end() || fn.locals[found->second].type != fn.locals[slot].type)
                    throw at(source, pattern.parts[index].span, "LYT0011", "OR 模式的每个分支必须绑定相同名称和类型");
            }
        }
        for (std::size_t index = 0; index < bindings.size(); ++index) {
            std::unordered_map<std::size_t, std::size_t> slots;
            for (const auto& [name, slot] : bindings[index]) {
                auto canonicalSlot = canonical.at(name);
                slots.emplace(slot, canonicalSlot);
                if (index) {
                    auto sourceBinding = fn.locals[slot].declaration;
                    auto canonicalBinding = fn.locals[canonicalSlot].declaration;
                    if (sourceBinding && canonicalBinding)
                        fn.references.push_back({{fn.syntax.file, *sourceBinding}, {fn.syntax.file, *canonicalBinding}, {}});
                }
            }
            remapPatternSlots(checked[index], slots);
        }
        for (const auto& [name, slot] : canonical) {
            if (!scopes.back().emplace(name, slot).second) {
                auto declaration = fn.locals[slot].declaration.value_or(pattern.span);
                throw at(source, declaration, "LYN0002", "名称已在此模式作用域声明");
            }
        }
        return {CheckedAlternatives{}, std::move(checked)};
    }

    CheckedPattern checkPattern(const Pattern& pattern, Type subject) {
        auto checked = patternNode(pattern, subject);
        checked.site = pattern.span;
        return checked;
    }

    CheckedPattern patternNode(const Pattern& pattern, Type subject) {
        const auto& node = pattern.node;
        if (std::holds_alternative<PatternAlternatives>(node)) return alternativesPattern(pattern, subject);
        if (const auto* list = std::get_if<PatternList>(&node)) {
            if (subject.kind != Type::List) throw at(source, pattern.span, "LYT0011", "列表模式不能匹配 " + typeName(module, subject));
            auto element = module.listElements[subject.shape];
            CheckedPattern tail;
            if (list->rest) {
                auto slot = fn.locals.size();
                fn.locals.push_back({subject, false, currentWorker()});
                declare(*list->rest, slot);
                tail.node = PatternListRest{slot};
            } else if (!list->openEnd) tail.node = PatternConstructor(ListTag{false, element, subject});
            for (std::size_t index = pattern.parts.size(); index-- > 0;) {
                auto head = checkPattern(pattern.parts[index], element);
                tail = {PatternConstructor(ListTag{true, element, subject}), {std::move(head), std::move(tail)}};
            }
            return tail;
        }
        if (auto* named = std::get_if<PatternName>(&node)) return namedPattern(pattern, subject, *named);
        if (auto* tag = std::get_if<SumTag>(&node)) return sumPattern(pattern, subject, *tag);
        if (std::holds_alternative<std::monostate>(node)) return {};
        if (auto* range = std::get_if<PatternIntegerRange>(&node)) {
            if (!integerType(subject)) throw at(source, pattern.span, "LYT0011", "整数区间模式不能匹配 " + typeName(module, subject));
            checkIntegerLiteral(pattern.span, subject, range->lower);
            checkIntegerLiteral(pattern.span, subject, range->upper);
            return {CheckedIntegerRange{integerBits(range->lower), integerBits(range->upper), range->inclusive, subject.kind == Type::Int}};
        }
        if (auto* literal = std::get_if<IntegerLiteral>(&node)) {
            if (!integerType(subject)) throw at(source, pattern.span, "LYT0011", "整数字面量不能匹配 " + typeName(module, subject));
            checkIntegerLiteral(pattern.span, subject, *literal);
            return {integerBits(*literal)};
        }
        if (auto* literal = std::get_if<CharLiteral>(&node)) {
            if (subject != Type::Char) throw at(source, pattern.span, "LYT0011", "字符字面量不能匹配 " + typeName(module, subject));
            return {static_cast<std::uint64_t>(literal->point)};
        }
        auto literal = std::holds_alternative<bool>(node) ? Type::Bool : Type::String;
        if (subject != literal)
            throw at(source, pattern.span, "LYT0011", typeName(module, literal) + " 字面量不能匹配 " + typeName(module, subject));
        if (auto* flag = std::get_if<bool>(&node)) return {PatternConstructor(*flag)};
        return {std::get<StringLiteral>(node)};
    }

    static bool hasConstant(const CheckedPattern& pattern) {
        return std::holds_alternative<PatternConstant>(pattern.node) || std::ranges::any_of(pattern.parts, hasConstant);
    }

    static bool hasUninstantiatedConstant(const CheckedPattern& pattern) {
        auto constant = std::get_if<PatternConstant>(&pattern.node);
        return (constant && constant->target.kind == ConstantUse::Uninstantiated) || std::ranges::any_of(pattern.parts, hasUninstantiatedConstant);
    }

    void checkExhaustiveness(Type subject, Span site, std::span<const CheckedPattern* const> patterns, PatternUse use) {
        if (std::ranges::any_of(patterns, [](const auto* pattern) { return hasUninstantiatedConstant(*pattern); })) return;
        if (std::ranges::any_of(patterns, [&](const auto* pattern) { return hasConstant(*pattern); })) {
            std::vector<CheckedPattern> deferred;
            for (const auto* pattern : patterns) deferred.push_back(*pattern);
            module.deferredPatternChecks.push_back({fn.syntax.file, site, subject, std::move(deferred), use});
        } else if (auto missing = missingPattern(module, subject, patterns, use)) throw uncoveredPattern(source, site, use, *missing);
    }

    static bool optionPattern(const Pattern& pattern) {
        if (const auto* tag = std::get_if<SumTag>(&pattern.node)) return optionTag(*tag);
        return std::holds_alternative<PatternAlternatives>(pattern.node) && std::ranges::any_of(pattern.parts, optionPattern);
    }

    static bool matchesTag(const CheckedPattern& pattern, SumTag wanted) {
        if (const auto* key = std::get_if<PatternConstructor>(&pattern.node)) return *key == PatternConstructor(wanted);
        if (std::holds_alternative<CheckedAlternatives>(pattern.node))
            return std::ranges::any_of(pattern.parts, [&](const auto& part) { return matchesTag(part, wanted); });
        return true;
    }

    bool coversTag(const CheckedPattern& pattern, Type option, SumTag wanted) const {
        if (hasConstant(pattern)) return false;
        CheckedPattern other{PatternConstructor(wanted == SumTag::None ? SumTag::Some : SumTag::None)};
        if (wanted == SumTag::None) other.parts.emplace_back();
        const CheckedPattern* rows[] = {&pattern, &other};
        return !missingPattern(module, option, rows, PatternUse::Match);
    }

    Type infer(ExprId id, const Match& match, std::optional<Type> expected, bool discard) {
        std::optional<Type> subjectHint, fallback;
        if (match.optional == OptionalForm::Default && untypedOption(match.subject)) {
            auto element = expected;
            if (!element) {
                auto entry = present;
                fallback = visit(match.arms.back().value);
                present = std::move(entry);
                element = *fallback == Type::Never ? Type{Type::Unit} : *fallback;
            }
            subjectHint = symbols.sum(Type::Option, *element);
        }
        bool testsOption = match.optional != OptionalForm::None || std::ranges::any_of(match.arms, [](const auto& arm) { return optionPattern(arm.pattern); });
        auto subject = testsOption ? inspectOption(match.subject, subjectHint) : inspect(match.subject, subjectHint);
        if (subject == Type::Never) return subject;
        if (match.optional != OptionalForm::None && subject.kind != Type::Option)
            throw at(source, match.operation, "LYT0010", "可空运算符需要 Option，实际是 " + typeName(module, subject));
        bool discardArms = discard && match.optional == OptionalForm::None;
        auto& checked = fn.expressions[id].patterns;
        checked.reserve(match.arms.size());
        std::vector<const CheckedPattern*> patterns;
        std::optional<Type> result;
        auto entry = present;
        auto remaining = std::optional(entry);
        std::optional<Facts> exits;
        auto local = subject.kind == Type::Option ? stableLocal(match.subject, Type::Option) : std::nullopt;
        const auto payload = local ? std::optional(module.sumTypes[subject.shape].success) : std::nullopt;
        for (const auto& arm : match.arms) {
            present = remaining.value_or(entry);
            scopes.emplace_back();
            checked.push_back(checkPattern(arm.pattern, subject));
            if (!arm.guard) patterns.push_back(&checked.back());
            bool canReach = remaining.has_value();
            if (local) {
                auto known = present.find(*local);
                bool possibleSome = known == present.end() || known->second.has_value();
                bool possibleNone = known == present.end() || !known->second;
                bool some = possibleSome && matchesTag(checked.back(), SumTag::Some);
                bool none = possibleNone && matchesTag(checked.back(), SumTag::None);
                canReach &= some || none;
                if (some != none) present[*local] = some ? payload : std::nullopt;
                if (remaining && !arm.guard) {
                    possibleSome &= !coversTag(checked.back(), subject, SumTag::Some);
                    possibleNone &= !coversTag(checked.back(), subject, SumTag::None);
                    if (!possibleSome && !possibleNone) remaining.reset();
                    else if (possibleSome != possibleNone) (*remaining)[*local] = possibleSome ? payload : std::nullopt;
                }
            }
            bool mayEnter = !arm.guard || visit(*arm.guard, Type::Bool) != Type::Never;
            if (arm.guard && mayEnter) present.merge(conditionFacts(*arm.guard, true));
            auto hint = result ? result : expected;
            auto ignoreValue = discardArms || !mayEnter;
            Type value;
            if (match.optional == OptionalForm::Access && &arm == &match.arms.front()) {
                value = visit(arm.value);
                if (value != Type::Never && value.kind != Type::Option) value = fit(arm.value, value, symbols.sum(Type::Option, value));
            } else if (match.optional == OptionalForm::Access) {
                if (!hint || hint->kind != Type::Option) hint = symbols.sum(Type::Option, Type::Unit);
                value = visit(arm.value, hint);
            } else if (fallback && &arm == &match.arms.back()) value = *fallback;
            else value = yield(arm.value, ignoreValue ? std::nullopt : (match.optional == OptionalForm::None ? expected : hint), ignoreValue, collecting(id));
            if (mayEnter && value != Type::Never && !result) result = discardArms ? Type::Unit : value;
            if (canReach && mayEnter && value != Type::Never) exits = exits ? bothPaths(*exits, present) : present;
            scopes.pop_back();
        }
        present = exits.value_or(std::move(entry));
        checkExhaustiveness(subject, fn.syntax.expressions[id].span, patterns, PatternUse::Match);
        if (!probing && !inferredReturn && match.optional == OptionalForm::None) {
            MatchCoverage coverage{fn.syntax.file, subject, {}};
            for (std::size_t index = 0; index < match.arms.size(); ++index)
                coverage.arms.push_back({checked[index], match.arms[index].guard.has_value()});
            module.matchCoverage.push_back(std::move(coverage));
        }
        return discard && match.optional != OptionalForm::None ? Type{Type::Unit} : result.value_or(Type::Never);
    }

    std::size_t captureSlot(std::size_t slot, Span site) {
        for (const auto& worker : workers) if (slot < worker.firstLocal) {
            if (fn.locals[slot].passing != Passing::Value)
                throw at(source, site, "LYT0022", "不能在闭包、任务或 defer 中捕获 in/ref 形参；先保存按值快照");
            if (worker.compileTime) throw at(source, site, "LYCT0001", "块内 const 不能引用运行时绑定或 this");
            fn.locals[slot].captured = true;
            auto& captures = fn.expressions[worker.id].captures;
            if (std::ranges::find(captures, slot) == captures.end()) captures.push_back(slot);
        }
        return slot;
    }

    Type infer(ExprId id, const This& self, auto, bool) {
        auto site = fn.syntax.expressions[id].span;
        auto receiver = receivers.rbegin();
        if (self.label) {
            auto key = localKey(*self.label);
            receiver = std::find_if(receivers.rbegin(), receivers.rend(), [&](const auto& scope) { return scope.label && localKey(*scope.label) == key; });
            if (receiver == receivers.rend()) throw at(source, self.label->span, "LYT0018", "找不到可见的接收者标签：" + self.label->text);
            refer(*self.label, fn.syntax.file, receiver->label->span, EditorKind::Label);
        } else if (receiver == receivers.rend()) throw at(source, site, "LYT0018", "this 只能用于实例方法、init 或带接收者的 lambda");
        fn.expressions[id].target = captureSlot(receiver->slot, site);
        return fn.locals[receiver->slot].type;
    }

    std::pair<Type, std::vector<Type>> functionValue(std::size_t index, const Identifier& name, std::optional<Type> expected,
        std::span<const Type> ownerTypes = {}, std::size_t skip = 0) {
        const auto& item = symbols.callables[index];
        if (std::ranges::any_of(symbols.declaration(item).parameters, [](const auto& param) { return param.passing != Passing::Value; }))
            throw at(source, name.span, "LYT0022", "有 in/ref 形参的函数或方法必须直接调用，不能用作普通函数值");
        if (item.generic) {
            std::vector<Type> types(ownerTypes.begin(), ownerTypes.end());
            if (types.size() != item.generic->typeParameters.size()) {
                if (!expected || expected->kind != Type::Closure) throw at(source, name.span, "LYG0002", "泛型函数值需要明确的函数类型：" + name.text);
                const auto& shape = module.signatures[expected->shape];
                if (shape.parameters.size() + skip != item.generic->parameters.size()) throw at(source, name.span, "LYT0015", "函数值的形参数量与目标类型不符");
                std::vector<GenericArgument<Type>> inputs;
                for (std::size_t slot = 0; slot < shape.parameters.size(); ++slot) {
                    auto type = shape.parameters[slot];
                    if (item.generic->parameters[slot + skip].variadic) {
                        if (type.kind != Type::List) throw at(source, name.span, "LYT0015", "变长函数作为函数值时，最后一个形参接收 List");
                        type = module.listElements[type.shape];
                    }
                    inputs.push_back({slot + skip, type, name.span});
                }
                auto wanted = std::optional(shape.result);
                if (item.generic->isAsync) wanted = shape.result.kind == Type::Task ? std::optional(module.taskResults[shape.result.shape]) : std::nullopt;
                types = inferGenericArguments<Type>(*item.generic, Call{name, {}}, name.span, ownerTypes, inputs, wanted, source, [&](Type value) { return typeName(module, value); },
                        [&](Type value, const std::string& key, std::size_t slot) { return symbols.project(value, key, slot); }, [](Type, Type) -> std::optional<Type> { return std::nullopt; },
                        [&](const Identifier& annotation) { return symbols.expandAliases(annotation, symbols.sources[item.generic->file]); });
            }
            symbols.requireBounds(*item.generic, types, source, name.span);
            std::vector<Type> parameters;
            for (const auto& param : std::span(item.generic->parameters).subspan(skip)) {
                auto type = symbols.resolve(*item.generic, param.type, types);
                parameters.push_back(param.variadic ? symbols.list(type) : type);
            }
            auto result = symbols.resolve(*item.generic, symbols.resultAnnotation(item, source, name.span), types);
            return {symbols.closure(std::move(parameters), item.generic->isAsync ? symbols.task(result) : result), std::move(types)};
        }
        const auto& target = module.functions[item.target];
        std::vector<Type> parameters;
        for (auto slot = skip; slot < target.syntax.parameters.size(); ++slot) parameters.push_back(target.locals[slot].type);
        auto result = target.syntax.result.text.empty() ? symbols.resolve(target.syntax, symbols.resultAnnotation(item, source, name.span), {}) : target.result;
        return {symbols.closure(std::move(parameters), target.syntax.isAsync ? symbols.task(result) : result), {}};
    }

    std::size_t selectFunctionValue(const Identifier& name, std::span<const std::size_t> candidates, std::optional<Type> expected,
        std::span<const Type> ownerTypes = {}, std::size_t skip = 0) {
        std::vector<std::size_t> matches;
        if (expected && expected->kind == Type::Closure) {
            for (auto candidate : candidates) {
                Symbols::TypeTrial transaction{symbols};
                try {
                    if (functionValue(candidate, name, expected, ownerTypes, skip).first == *expected) matches.push_back(candidate);
                } catch (const Diagnostic&) {
                    continue;
                }
            }
            auto generic = [&](auto index) { return symbols.declaration(symbols.callables[index]).typeParameters.size() > ownerTypes.size(); };
            if (std::ranges::any_of(matches, [&](auto index) { return !generic(index); })) std::erase_if(matches, generic);
        }
        if (matches.size() == 1) return matches.front();
        auto error = at(source, name.span, "LYT0019", !expected || expected->kind != Type::Closure ? "重载函数值需要明确的函数类型：" + name.text :
            matches.empty() ? "没有重载签名匹配 " + typeName(module, *expected) : "多个重载签名匹配 " + typeName(module, *expected));
        for (auto index : matches.empty() ? candidates : std::span<const std::size_t>(matches)) error.message += "\n  " + symbols.signature(index, name.text);
        throw error;
    }

    Type infer(ExprId id, const Identifier& name, std::optional<Type> expected, bool) {
        if (auto slot = lookupLocal(name)) return readLocal(id, name, *slot);
        if (linkedName(name).starts_with(pendingTypedDeclaration))
            throw at(source, name.span, "LYM0004", "编译期阶段环：类型查询依赖尚未生成的类型宏声明：" + name.text);
        if (name.moduleAlias) throw at(source, name.span, "LYN0003", "模块不是运行时值；请用点号访问公开声明：" + name.text);
        auto candidates = symbols.visibleFunctions(source, name);
        if (candidates.empty()) throw missingName(source, name.span, "LYN0001", "找不到绑定：" + name.text, MissingNameKind::Value, name.text);
        if (expected && expected->kind == Type::Option) expected = module.sumTypes[expected->shape].success;
        auto index = candidates.size() == 1 ? candidates.front() : selectFunctionValue(name, candidates, expected);
        const auto& item = symbols.callables[index];
        const auto& syntax = symbols.declaration(item);
        refer(name, syntax.file, syntax.name.span);
        if (syntax.constant == ConstKind::Value) {
            fn.expressions[id].constantRef = ConstantUse{ConstantUse::Global, item.target};
            return module.functions[item.target].result;
        }
        auto [type, types] = functionValue(index, name, expected);
        if (!item.generic) fn.expressions[id].functionRef = item.target;
        else if (materializing()) fn.expressions[id].functionRef = symbols.instantiate(index, types, source, name.span);
        fn.expressions[id].callableType = type;
        return type;
    }

    std::optional<Type> boundMethodValue(ExprId id, const Identifier& name, std::optional<Type> expected, const Overloads& methods, std::span<const Type> ownerTypes) {
        auto found = methods.find(name.text);
        if (found == methods.end()) return {};
        auto candidates = symbols.visibleCandidates(found->second, source);
        if (candidates.empty()) throw at(source, name.span, "LYN0003", "实例方法不可见：" + name.text);
        if (expected && expected->kind == Type::Option) expected = module.sumTypes[expected->shape].success;
        auto index = candidates.size() == 1 ? candidates.front() : selectFunctionValue(name, candidates, expected, ownerTypes, 1);
        const auto& item = symbols.callables[index];
        const auto& syntax = symbols.declaration(item);
        refer(name, syntax.file, syntax.name.span);
        auto [type, types] = functionValue(index, name, expected, ownerTypes, 1);
        auto& info = fn.expressions[id];
        info.callee = Callee::BoundMethod;
        info.callableType = type;
        if (!item.generic) info.functionRef = item.target;
        else if (materializing()) info.functionRef = symbols.instantiate(index, types, source, name.span);
        return type;
    }

    Type infer(ExprId id, const Lambda& lambda, std::optional<Type> expected, bool) {
        if (expected && expected->kind == Type::Option) expected = module.sumTypes[expected->shape].success;
        LambdaHints context;
        auto& hints = context.types;
        if (expected && expected->kind == Type::Closure) {
            const auto& shape = module.signatures[expected->shape];
            for (auto param : shape.parameters) hints.push_back(param);
            hints.push_back(shape.result);
            context.receiver = shape.receiver;
        } else if (auto found = lambdaHints.find(id); found != lambdaHints.end()) context = found->second;
        auto errorSite = fn.syntax.expressions[id].span;
        auto receiver = static_cast<std::size_t>(context.receiver);
        if (lambda.label && !context.receiver) throw at(source, lambda.label->span, "LYT0018", "只有接收者 lambda 可以声明 this 标签；请提供带接收者的函数类型");
        if (context.receiver && !hints.front()) {
            auto error = at(source, errorSite, "LYT0015", "无法推断 lambda 接收者类型");
            error.hint = "标注接收者函数类型，或为调用写出类型实参。";
            throw error;
        }
        if (lambda.implicit && (hints.empty() || hints.size() > receiver + 2)) throw at(source, {errorSite.begin, errorSite.begin + 1}, "LYT0015", "尾部块需要零个或一个普通形参；多个参数请写显式 lambda");
        auto count = lambda.implicit ? hints.size() - receiver - 1 : lambda.parameters.size();
        if (!hints.empty() && count + receiver + 1 != hints.size()) throw at(source, errorSite, "LYT0015", "lambda 的形参数量与目标函数类型不符");
        std::optional<Type> result = hints.empty() ? std::nullopt : hints.back();
        if (lambda.isAsync && result) result = result->kind == Type::Task ? std::optional(module.taskResults[result->shape]) : std::nullopt;
        if (lambda.result) result = symbols.resolve(fn.syntax, *lambda.result, variables);
        workers.push_back({id, fn.locals.size(), result});
        scopes.emplace_back();
        auto entry = present;
        auto previous = std::exchange(loops, {});
        std::vector<Type> parameters;
        if (context.receiver) {
            auto slot = fn.locals.size();
            auto type = hints.front().value();
            fn.locals.push_back({type, false, id});
            fn.expressions[id].argumentSlots.push_back(slot);
            parameters.push_back(type);
            receivers.push_back({slot, lambda.label ? &*lambda.label : nullptr, true});
            if (lambda.label) refer(*lambda.label, fn.syntax.file, lambda.label->span, EditorKind::Label);
        }
        for (std::size_t index = 0; index < count; ++index) {
            auto name = lambda.implicit ? Identifier{"it", {errorSite.begin, errorSite.begin + 1}} : lambda.parameters[index].name;
            auto type = hints.empty() ? std::nullopt : hints[receiver + index];
            if (!lambda.implicit && lambda.parameters[index].type) type = symbols.resolve(fn.syntax, *lambda.parameters[index].type, variables);
            if (!type) throw at(source, name.span, "LYT0015", "无法推断 lambda 形参类型：" + name.text);
            parameters.push_back(*type);
            auto slot = fn.locals.size();
            fn.locals.push_back({*type, false, id});
            declare(name, slot, true);
            fn.expressions[id].argumentSlots.push_back(slot);
        }
        if (!result) result = probeJoin(lambda.body, true).value_or(Type::Never);
        workers.back().result = result;
        visit(lambda.body, result);
        if (context.receiver) receivers.pop_back();
        scopes.pop_back();
        workers.pop_back();
        present = std::move(entry);
        loops = std::move(previous);
        return symbols.closure(std::move(parameters), lambda.isAsync ? symbols.task(*result) : *result, context.receiver);
    }

    Type infer(ExprId id, const Binding& binding, auto, bool) {
        std::optional<Type> annotation;
        if (binding.annotation) annotation = symbols.resolve(fn.syntax, *binding.annotation, variables);
        if (binding.constant) {
            auto type = annotation.value();
            workers.push_back({id, fn.locals.size(), type, {}, true});
            auto previous = std::exchange(loops, {});
            auto entry = std::move(present);
            present.clear();
            scopes.emplace_back();
            visit(binding.value, type);
            scopes.pop_back();
            present = std::move(entry);
            loops = std::move(previous);
            workers.pop_back();
            auto slot = fn.locals.size();
            auto& local = fn.locals.emplace_back(type, false, currentWorker());
            local.constant = ConstantUse{ConstantUse::Uninstantiated};
            if (materializing()) {
                local.constant = ConstantUse{ConstantUse::Block, module.blockConstants.size()};
                fn.expressions[id].target = local.constant->index;
                module.blockConstants.push_back({functionIndex.value(), binding.value, type, binding.name});
            }
            declare(binding.name, slot);
            return Type::Unit;
        }
        auto value = visit(binding.value, annotation);
        auto slot = fn.locals.size();
        fn.locals.push_back({annotation.value_or(value), binding.writable, currentWorker()});
        declare(binding.name, slot);
        fn.expressions[id].target = slot;
        if (!annotation && value != Type::Never) indexType(binding.name.span, binding.name.text, value);
        return value == Type::Never ? Type::Never : Type::Unit;
    }

    Type infer(ExprId id, const PatternBinding& binding, auto, bool) {
        auto annotation = binding.annotation ? std::optional(symbols.resolve(fn.syntax, *binding.annotation, variables)) : std::nullopt;
        auto value = visit(binding.value, annotation);
        if (value == Type::Never) return value;
        auto firstLocal = fn.locals.size();
        auto& checked = fn.expressions[id].patterns;
        checked.push_back(checkPattern(binding.pattern, value));
        const CheckedPattern* pattern = &checked.front();
        checkExhaustiveness(value, binding.pattern.span, {&pattern, 1}, PatternUse::Binding);
        if (editor && !annotation) for (const auto& local : std::span(fn.locals).subspan(firstLocal))
            if (local.declaration) indexType(*local.declaration, local.name, local.type);
        return Type::Unit;
    }

    std::vector<ArgumentShape> argumentShapes(const Call& call, bool acceptsTail) const {
        std::vector<ArgumentShape> shapes;
        for (const auto& arg : call.arguments) {
            auto site = arg.spread.value_or(fn.syntax.expressions[arg.value].span);
            std::optional<std::string_view> label;
            if (arg.label) { site = arg.label->span; label = arg.label->text; }
            if (arg.trailing && !acceptsTail) throw at(source, *arg.trailing, "LYT0015", "尾部 lambda 需要固定的末尾函数形参");
            shapes.push_back({label, arg.spread.has_value(), arg.trailing.value_or(site), arg.trailing.has_value()});
        }
        return shapes;
    }

    bool atEditorProbe(const Identifier& name) const {
        return editor && editor->probe && editor->probe->path == source.path && editor->probe->marker == name.text;
    }

    std::optional<std::size_t> editorArgument(const Call& call) const {
        if (!editor || !editor->probe || editor->probe->path != source.path) return {};
        for (std::size_t index = 0; index < call.arguments.size(); ++index)
            if (auto name = std::get_if<Identifier>(&fn.syntax.expressions[call.arguments[index].value].node); name && atEditorProbe(*name)) return index;
        return {};
    }

    struct EditorBinding { CallPlan supplied; std::optional<std::size_t> active; };

    EditorBinding editorBinding(const Call& call, std::size_t cursor, std::span<const ParameterShape> parameters, std::vector<ArgumentShape> shapes) {
        const auto& active = call.arguments[cursor];
        std::optional<std::string_view> label;
        if (active.label) label = active.label->text;
        shapes.insert(shapes.begin() + cursor, {label, active.spread.has_value(), call.name.span});
        try {
            auto plan = bindArguments(parameters, shapes, source, call.name.span, call.name.text, true);
            auto slot = plan.explicitSlots[cursor].index;
            plan.explicitSlots.erase(plan.explicitSlots.begin() + cursor);
            return {std::move(plan), slot};
        } catch (const Diagnostic&) {
            if (label) throw;
        }
        shapes.erase(shapes.begin() + cursor);
        return {bindArguments(parameters, shapes, source, call.name.span, call.name.text, true), {}};
    }

    void addEditorSignature(EditorSignature signature, std::span<const ParameterShape> parameters, const EditorBinding& binding) {
        signature.active = binding.active;
        for (std::size_t slot = 0; slot < parameters.size(); ++slot) {
            if (parameters[slot].name.empty() || parameters[slot].variadic ||
                std::ranges::any_of(binding.supplied.explicitSlots, [&](const auto& filled) { return filled.index == slot; })) continue;
            auto spelling = editorIdentifier(parameters[slot].name);
            editor->probe->labels.push_back({spelling + ':', EditorKind::Parameter, {}, signature.parameters[slot].label, {}, spelling + ": "});
        }
        editor->probe->signatures.push_back(std::move(signature));
    }

    void editorCallable(ExprId id, const Call& call, const Function& target, std::span<const Type> ownerTypes,
        std::size_t cursor, std::span<const Field> fields = {}) {
        Symbols::TypeTrial transaction{symbols};
        auto body = fn;
        auto checker = trial(body);
        checker.editor = nullptr;
        auto preceding = call;
        preceding.arguments.erase(preceding.arguments.begin() + cursor);
        auto skip = static_cast<std::size_t>(target.hasReceiver);
        std::vector<ParameterShape> parameters;
        for (auto slot = skip; slot < target.parameters.size(); ++slot) {
            auto& parameter = target.parameters[slot];
            parameters.push_back({parameter.name.text, fields.empty() ? bool(parameter.defaultValue) : bool(fields[slot].defaultValue), parameter.variadic});
        }
        try {
            std::vector<Type> known(ownerTypes.begin(), ownerTypes.end());
            for (const auto& annotation : call.typeArguments) known.push_back(symbols.resolve(fn.syntax, annotation, variables));
            if (known.size() > target.typeParameters.size()) return;
            auto shapes = argumentShapes(preceding, !parameters.empty() && !parameters.back().variadic &&
                functionTypeForm(symbols.expandAliases(target.parameters.back().type, symbols.sources[target.file]).name));
            auto binding = editorBinding(call, cursor, parameters, std::move(shapes));
            auto& slots = body.expressions[id].argumentSlots;
            slots.clear();
            for (const auto& item : binding.supplied.explicitSlots) slots.push_back(item.index);
            std::vector<bool> checked(preceding.arguments.size());
            for (std::size_t index = 0; index < preceding.arguments.size(); ++index) {
                auto argument = preceding.arguments[index].value;
                auto learned = checker.argumentHints(id, preceding, target, checked, known, {});
                const auto& annotation = target.parameters[slots[index] + skip].type;
                auto expected = symbols.resolveWith(typeForm(annotation.text), symbols.sources[target.file], annotation.span, target.typeParameters,
                    [&](auto parameter) { return learned[parameter]; });
                if (!expected && checker.needsArgumentHint(argument)) continue;
                if (expected && preceding.arguments[index].spread) expected = symbols.list(*expected);
                auto actual = checker.inspect(argument, expected);
                checker.fitArgument(argument, actual, expected, preceding.arguments[index].spread.has_value());
                checked[index] = true;
            }
            auto learned = checker.argumentHints(id, preceding, target, checked, known, {});
            bool concrete = std::ranges::all_of(learned, [](const auto& type) { return type.has_value(); });
            if (concrete) {
                known.clear();
                for (const auto& type : learned) known.push_back(*type);
                symbols.requireBounds(target, known, source, call.name.span);
            }
            auto signature = symbols.editorSignature(target, editorSpelling(source, call.name), known);
            addEditorSignature(std::move(signature), parameters, binding);
        } catch (const Diagnostic&) {}
    }

    template<class GetName, class GetType>
    bool arguments(ExprId id, const Call& call, std::size_t count, GetName getName, GetType getType) {
        rejectReferenceArguments(call);
        std::vector<ParameterShape> parameters;
        for (std::size_t slot = 0; slot < count; ++slot) parameters.push_back({getName(slot), false, false});
        auto last = count ? std::optional<Type>(getType(count - 1)) : std::nullopt;
        if (auto cursor = editorArgument(call)) {
            auto filled = call;
            filled.arguments.erase(filled.arguments.begin() + *cursor);
            auto signature = EditorSignature{"fn " + call.name.text + '(', {}, {}};
            for (std::size_t slot = 0; slot < count; ++slot) {
                auto name = std::string(getName(slot));
                auto expected = std::optional<Type>(getType(slot));
                auto type = expected ? typeName(module, *expected) : "value";
                auto label = name.empty() ? type : name + ": " + type;
                if (slot) signature.label += ", ";
                signature.label += label;
                signature.parameters.push_back({std::move(name), std::move(label)});
            }
            signature.label += ')';
            if (call.name.text == "print") {
                auto builtin = editorBuiltins(false).front();
                signature.label = std::move(builtin.detail);
                signature.documentation = std::move(builtin.documentation);
                signature.parameters.front().label = "value: Number | Bool | Char | String";
            }
            auto shapes = argumentShapes(filled, last && last->kind == Type::Closure);
            auto binding = editorBinding(call, *cursor, parameters, std::move(shapes));
            addEditorSignature(std::move(signature), parameters, binding);
            throw EditorProbeFinished{};
        }
        auto shapes = argumentShapes(call, last && last->kind == Type::Closure);
        if (count != shapes.size() && (shapes.empty() || !shapes.back().trailing)) throw at(source, call.name.span, "LYT0002", call.name.text + " 需要 " + std::to_string(count) + " 个实参");
        auto plan = bindArguments(parameters, shapes, source, call.name.span, call.name.text);
        bool exits = false;
        for (std::size_t index = 0; index < call.arguments.size(); ++index) {
            auto slot = plan.explicitSlots[index].index;
            fn.expressions[id].argumentSlots.push_back(slot);
            exits |= visit(call.arguments[index].value, getType(slot)) == Type::Never;
        }
        return exits;
    }

    template<class GetType>
    bool functionArguments(ExprId id, const Call& call, const Function& target, GetType getType, bool deferContextual = false, std::span<const Field> fields = {}) {
        auto skip = static_cast<std::size_t>(call.receiver.has_value());
        std::vector<ParameterShape> parameters;
        for (auto slot = skip; slot < target.parameters.size(); ++slot) {
            const auto& parameter = target.parameters[slot];
            auto defaulted = fields.empty() ? parameter.defaultValue.has_value() : fields[slot].defaultValue.has_value();
            parameters.push_back({parameter.name.text, defaulted, parameter.variadic});
        }
        auto arguments = argumentShapes(call, !call.arguments.empty() && call.arguments.back().trailing && !parameters.empty() && !parameters.back().variadic &&
            functionTypeForm(symbols.expandAliases(target.parameters.back().type, symbols.sources[target.file]).name));
        auto plan = bindArguments(parameters, arguments, source, call.name.span, call.name.text);
        auto& info = fn.expressions[id];
        for (auto slot : plan.defaults) info.omittedDefaults.push_back(slot + skip);
        bool exits = false;
        std::vector<std::size_t> order, contextual;
        std::vector<bool> checked(call.arguments.size());
        for (std::size_t index = 0; index < call.arguments.size(); ++index) {
            info.argumentSlots.push_back(plan.explicitSlots[index].index);
            auto& pending = deferContextual && needsArgumentHint(call.arguments[index].value) ? contextual : order;
            pending.push_back(index);
        }
        order.insert(order.end(), contextual.begin(), contextual.end());
        for (auto index : order) {
            auto selected = plan.explicitSlots[index];
            const auto& argument = call.arguments[index];
            const auto& parameter = target.parameters[selected.index + skip];
            auto expr = argument.value;
            if (argument.passing != parameter.passing) {
                auto message = parameter.passing == Passing::Value ? std::string("按值形参不接受 in/ref 实参") :
                    "形参 " + parameter.name.text + " 的实参必须显式写 " + std::string(passingName(parameter.passing));
                throw at(source, arguments[index].site, "LYT0022", std::move(message));
            }
            std::optional<Type> type = getType(selected.index + skip, index, checked);
            if (type && selected.mode == ArgumentMode::Spread) type = symbols.list(*type);
            auto inferred = argument.passing == Passing::Value ? inspect(expr, type) : referenceArgument(argument);
            if (selected.mode == ArgumentMode::Item && type && *type != Type::Any && inferred.kind == Type::List && module.listElements[inferred.shape] == *type) {
                auto error = mismatch(module, source, arguments[index].site, *type, inferred);
                error.hint = "若要逐项传入列表，请在实参前写 ...。";
                throw error;
            }
            auto spread = selected.mode == ArgumentMode::Spread;
            if (spread && inferred != Type::Never && inferred.kind != Type::List) {
                auto site = Span{call.arguments[index].spread->begin, fn.syntax.expressions[expr].span.end};
                throw at(source, site, "LYT0001", "展开需要 List，实际是 " + typeName(module, inferred));
            }
            auto value = inferred;
            if (argument.passing == Passing::Value) value = fitArgument(expr, inferred, type, spread);
            else if (type && inferred != *type) throw mismatch(module, source, arguments[index].site, *type, inferred);
            if (const auto& label = call.arguments[index].label)
                refer(*label, target.file, target.parameters[selected.index + skip].name.span,
                    fields.empty() ? EditorKind::Parameter : EditorKind::Field);
            checked[index] = true;
            if (value == Type::Never) exits = true;
        }
        return exits;
    }

    std::size_t memberIndex(Type owner, const Identifier& name, const std::vector<Names>& tables) const {
        if (owner.kind == Type::Record) {
            const auto& names = tables[module.aggregates[owner.shape].declaration];
            if (auto found = names.find(name.text); found != names.end()) return found->second;
        }
        throw at(source, name.span, "LYN0001", typeName(module, owner) + " 没有成员：" + name.text);
    }

    void visible(std::size_t declaringFile, bool isPublic, const Identifier& name) const {
        if (!isPublic && symbols.sources[declaringFile].moduleId != source.moduleId) throw at(source, name.span, "LYN0003", "此成员是模块私有的：" + name.text);
    }

    const Identifier* enumNamespace(ExprId receiver) const {
        const auto& node = fn.syntax.expressions[receiver].node;
        const auto* name = std::get_if<Identifier>(&node);
        if (const auto* member = std::get_if<Member>(&node); member && member->name.moduleMember && namespaceReceiver(member->receiver)) name = &member->name;
        return name && !lookupLocal(*name) && !implicitMember(*name) && symbols.enums.contains(linkedName(*name)) ? name : nullptr;
    }

    std::size_t variantIndex(std::size_t owner, const Identifier& name) const {
        const auto& variants = symbols.variants[owner];
        if (auto found = variants.find(name.text); found != variants.end()) return found->second;
        const auto& type = symbols.enumDeclarations[owner];
        auto error = at(source, name.span, "LYN0001", type.name.text + " 没有分支：" + name.text);
        noteInactiveMember(error, type.name.text, name.text);
        throw error;
    }

    void noteInactiveMember(Diagnostic& error, std::string_view nominal, std::string_view name) const {
        if (!symbols.parsed) return;
        auto separator = nominal.rfind("::");
        auto owner = separator == nominal.npos ? nominal : nominal.substr(separator + 2);
        auto scope = separator == nominal.npos ? std::string_view(source.moduleId) : nominal.substr(0, separator);
        noteInactiveDeclaration(error, symbols.sources, *symbols.parsed, scope, name, scope != source.moduleId, owner);
    }

    Diagnostic missingMember(Type owner, const Identifier& name) const {
        auto error = at(source, name.span, "LYN0001", typeName(module, owner) + " 没有成员：" + name.text);
        if (owner.kind == Type::Record) noteInactiveMember(error, module.aggregates[owner.shape].syntax.name.text, name.text);
        if (owner.kind == Type::Enum) noteInactiveMember(error, module.enums[owner.shape].syntax.name.text, name.text);
        return error;
    }

    void editorMembers(std::optional<ExprId> receiver, const TypeQualifier* qualifier, Span site) {
        editor->probe->receiverChecked = true;
        std::map<std::string, EditorSymbol> members;
        std::set<std::string> fields;
        auto add = [&](const std::string& name, EditorKind kind, std::string detail, std::string docs = {}) {
            auto spelling = editorIdentifier(name);
            if (!spelling.empty()) members.try_emplace(spelling, EditorSymbol{spelling, kind, {}, std::move(detail), std::move(docs)});
        };
        auto method = [&](std::size_t callable, const std::string& name, std::span<const Type> arguments, bool property = false) {
            if (fields.contains(name)) return;
            const auto& target = symbols.declaration(symbols.callables[callable]);
            if (!target.isPublic && symbols.sources[target.file].moduleId != source.moduleId) return;
            auto signature = symbols.editorSignature(target, editorIdentifier(name), arguments);
            if (property) {
                auto colon = signature.label.find("): ");
                if (colon != std::string::npos) signature.label = editorIdentifier(name) + signature.label.substr(colon + 1);
            }
            add(name, property ? EditorKind::Property : EditorKind::Method, std::move(signature.label), std::move(signature.documentation));
        };
        auto overloads = [&](const Overloads& table, std::span<const Type> arguments) {
            for (const auto& [name, entries] : table) for (auto callable : entries) method(callable, name, arguments);
        };
        auto shape = [&](const std::string& name, const RequiredMethod& method) {
            auto signature = name + '(';
            for (std::size_t slot = 0; slot < method.parameters.size(); ++slot) {
                if (slot) signature += ", ";
                if (!method.labels[slot].empty()) signature += method.labels[slot] + ": ";
                signature += typeName(module, method.parameters[slot]);
            }
            signature += "): " + typeName(module, method.result);
            if (method.asynchronous) signature = "async " + signature;
            add(name, EditorKind::Method, std::move(signature));
        };
        auto traitMembers = [&](Type owner, const Trait& trait, bool staticMember) {
            for (const auto& required : trait.methods) {
                if (required.staticMember != staticMember) continue;
                auto signature = symbols.requirement(trait, required);
                auto known = symbols.requirementTypes(owner, trait, source, site);
                auto description = describeFunction(symbols.sources[trait.file], signature, required.name.text, {}, {}, known.size());
                if (staticMember) description.label = "static " + description.label;
                add(required.name.text, EditorKind::Method, std::move(description.label), std::move(description.documentation));
            }
        };
        const Identifier* named = qualifier ? &qualifier->name : std::get_if<Identifier>(&fn.syntax.expressions[*receiver].node);
        if (!named && receiver) if (auto* member = std::get_if<Member>(&fn.syntax.expressions[*receiver].node);
                                  member && member->name.moduleMember && namespaceReceiver(member->receiver)) named = &member->name;
        if (named && !qualifier && source.typeReferenceAt(named->span).empty() && (lookupLocal(*named) || implicitMember(*named))) named = nullptr;
        auto key = named ? std::string_view(linkedName(*named)) : std::string_view{};
        auto qualifierArguments = [&] {
            std::vector<Type> arguments;
            if (qualifier) for (const auto& type : qualifier->arguments) arguments.push_back(symbols.resolve(fn.syntax, type, variables));
            return arguments;
        };
        if (auto parameter = named && source.typeReferenceAt(named->span).empty() ? genericParameter(fn.syntax, named->text) : std::nullopt) {
            auto owner = variables[*parameter];
            for (const auto& bound : symbols.contracts.constraints(owner)) if (!valueConstraint(bound)) traitMembers(owner, symbols.contracts.declaration(bound), true);
        } else if (auto item = symbols.enums.find(std::string(key)); item != symbols.enums.end()) {
            const auto& declaration = symbols.enumDeclarations[item->second];
            for (const auto& variant : declaration.cases) {
                std::string detail = editorSpelling(symbols.sources[declaration.file], declaration.name) + '.' + variant.name.text;
                if (!variant.fields.empty()) {
                    detail += '(';
                    for (const auto& field : variant.fields) {
                        if (&field != &variant.fields.front()) detail += ", ";
                        if (field.name) detail += field.name->text + ": ";
                        detail += editorSpelling(symbols.sources[declaration.file], field.type);
                    }
                    detail += ')';
                }
                add(variant.name.text, EditorKind::EnumCase, std::move(detail), documentationText(symbols.sources[declaration.file], variant.name.documentation));
            }
            overloads(symbols.enumStaticMethods[item->second], qualifierArguments());
        } else if (auto record = symbols.records.find(std::string(key)); record != symbols.records.end()) {
            overloads(symbols.staticMethods[record->second], qualifierArguments());
        } else if (auto alias = symbols.aliases.find(std::string(key)); alias != symbols.aliases.end()) {
            auto arguments = qualifierArguments();
            const auto& declaration = symbols.aliasDeclarations[alias->second];
            if (arguments.size() == declaration.typeParameters.size()) {
                auto owner = symbols.resolveAlias(declaration, arguments, source, site).value();
                const auto& statics = symbols.typeMethods(owner);
                if (!statics.empty()) overloads(statics, symbols.memberTypeArguments(owner));
            }
        } else if (auto statics = symbols.attachedBuiltinMethods(key); statics || key == "Task" || key == "CPtr" || key == "CCallback" || key == "Bytes") {
            if (statics) overloads(*statics, qualifierArguments());
            auto type = [&](std::string_view name) { return symbols.resolve(source, Identifier{std::string(name), site}); };
            for (const auto& rule : builtinCalls) if (rule.owner == key && (rule.context != "unsafe" || unsafeDepth)) {
                if (rule.callee == Callee::CallbackRegister) add(std::string(rule.name), EditorKind::Method, "register(callback, fallback): CCallback");
                else {
                    RequiredMethod method{{}, {}, type(rule.result), false};
                    for (auto [label, annotation] : rule.parameters) if (!label.empty()) {
                        method.labels.emplace_back(label);
                        method.parameters.push_back(type(annotation));
                    }
                    shape(std::string(rule.name), method);
                }
            }
        } else if (receiver) {
            auto owner = visit(*receiver);
            auto property = [&](const std::string& name, Type type) { add(name, EditorKind::Property, name + ": " + typeName(module, type)); };
            if (owner.kind == Type::Record || owner.kind == Type::Enum) {
                auto& arguments = symbols.instanceArguments(owner);
                if (owner.kind == Type::Record) {
                    const auto& record = module.aggregates[owner.shape];
                    for (std::size_t slot = 0; slot < record.fields.size(); ++slot) {
                        const auto& field = record.syntax.fields[slot];
                        fields.insert(field.name.text);
                        if (field.isPublic || symbols.sources[record.syntax.file].moduleId == source.moduleId)
                            add(field.name.text, EditorKind::Field, field.name.text + ": " + typeName(module, record.fields[slot]),
                                documentationText(symbols.sources[record.syntax.file], field.name.documentation));
                    }
                }
                for (const auto& [name, getter] : symbols.instanceProperties(owner)) method(getter, name, arguments, true);
                overloads(symbols.instanceMethods(owner), arguments);
            }
            symbols.builtinMembers(owner, {}, [&](std::string_view name, const Symbols::BuiltinMember& builtin) {
                if (builtin.context == Symbols::MemberContext::Unsafe && !unsafeDepth) return;
                if (builtin.context == Symbols::MemberContext::AsyncBody && !inAsync()) return;
                if (builtin.callee == Callee::Size) property(std::string(name), builtin.shape.result);
                else shape(std::string(name), builtin.shape);
            });
            symbols.builtinProperties(owner, {}, [&](auto name, auto type, auto, auto) { property(std::string(name), type); });
            if (!symbols.valueSupport(owner, ValueOperation::Equal).missing) shape("equals", {{"other"}, {owner}, Type::Bool, false});
            if (!symbols.valueSupport(owner, ValueOperation::Hash).missing) shape("hashCode", {{}, {}, Type::Int, false});
            if (!symbols.valueSupport(owner, ValueOperation::Compare).missing) shape("compareTo", {{"other"}, {owner}, Type::Int, false});
            if (owner.kind == Type::Dyn) traitMembers(owner, symbols.interfaceTrait(owner), false);
            for (const auto& bound : symbols.contracts.constraints(owner)) if (!valueConstraint(bound)) traitMembers(owner, symbols.contracts.declaration(bound), false);
            for (auto extension : symbols.visibleExtensions[fn.syntax.file]) {
                Symbols::TypeTrial transaction{symbols};
                try {
                    auto arguments = symbols.extensionTypes(extension, owner);
                    if (!arguments) continue;
                    const auto& group = symbols.extensionDeclarations[extension];
                    symbols.requireBounds(group.bounds, group.file, *arguments, source, site, group.typeParameters);
                    overloads(symbols.extensionMethods[extension], *arguments);
                    for (const auto& entry : group.properties) method(symbols.functionCallables[entry.getter], entry.name.text, *arguments, true);
                } catch (const Diagnostic&) {}
            }
        }
        for (auto& [name, member] : members) editor->probe->members.push_back(std::move(member));
        throw EditorProbeFinished{};
    }

    Type variant(ExprId id, const TypeQualifier& qualifier, const Call& call, std::optional<Type> expected, bool bare = false) {
        auto declaration = symbols.enums.at(linkedName(qualifier.name));
        const auto& syntax = symbols.enumDeclarations[declaration];
        auto index = variantIndex(declaration, call.name);
        const auto& entry = syntax.cases[index];
        if (bare && !entry.fields.empty()) throw at(source, call.name.span, "LYT0002", "带载荷的分支需要传入实参：" + call.name.text);
        if (!call.typeArguments.empty()) throw at(source, call.typeArguments.front().span, "LYG0001", "在枚举名称后指定类型实参");
        refer(qualifier.name, syntax.file, syntax.name.span);
        refer(call.name, syntax.file, entry.name.span);
        std::vector<Parameter> payload;
        for (const auto& field : entry.fields) payload.push_back({field.name.value_or(Identifier{"", field.type.span}), field.type});
        Function signature{syntax.file, entry.name, std::move(payload), nominalAnnotation(syntax), {}, 0, {}, syntax.isPublic, syntax.typeParameters, false, {}, false, syntax.bounds};
        Call construction{call.name, call.arguments, {}, qualifier.arguments};
        if (auto cursor = editorArgument(construction)) {
            editorCallable(id, construction, signature, {}, *cursor);
            throw EditorProbeFinished{};
        }
        if (expected && expected->kind == Type::Option) expected = module.sumTypes[expected->shape].success;
        auto [types, exits] = bindGeneric(id, construction, signature, expected);
        auto& info = fn.expressions[id];
        info.callee = Callee::Variant;
        info.target = index;
        return exits ? Type{Type::Never} : symbols.enumType(declaration, std::move(types), source, qualifier.name.span);
    }

    Type infer(ExprId id, const QualifiedMember& member, std::optional<Type> expected, bool) {
        if (atEditorProbe(member.name)) editorMembers({}, &member.owner, member.name.span);
        if (!symbols.enums.contains(linkedName(member.owner.name)))
            throw at(source, member.name.span, "LYP0001", "静态方法调用需要参数列表或尾部 lambda");
        return variant(id, member.owner, Call{member.name, {}}, expected, true);
    }

    Type infer(ExprId id, const Member& member, std::optional<Type> expected, bool) {
        if (atEditorProbe(member.name)) editorMembers(member.receiver, nullptr, member.name.span);
        if (const auto* item = enumNamespace(member.receiver)) return variant(id, TypeQualifier{*item}, Call{member.name, {}}, expected, true);
        auto owner = visit(member.receiver);
        if (owner == Type::Never) return owner;
        std::optional<Type> builtin;
        symbols.builtinProperties(owner, member.name.text, [&](auto, Type type, auto slot, auto) {
            fn.expressions[id].target = slot;
            builtin = type;
        });
        if (builtin) return *builtin;
        if (owner == Type::IntRange) {
            for (std::size_t slot = 0; slot < std::size(rangeFields); ++slot) if (member.name.text == rangeFieldNames[slot]) {
                fn.expressions[id].target = slot;
                return rangeFields[slot];
            }
        }
        if (owner == Type::String && (member.name.text == "size" || member.name.text == "byteSize")) return Type::Int;
        if (owner == Type::Bytes && member.name.text == "size") return Type::Int;
        if (owner == Type::Char && member.name.text == "codePoint") return number(Type::UInt, 32);
        if (owner.kind == Type::Exception) {
            auto slot = [&](ExceptionMember field, Type type) { fn.expressions[id].target = static_cast<std::size_t>(field); return type; };
            if (member.name.text == "message") return slot(ExceptionMember::Message, Type::String);
            if (owner == unwrapError && member.name.text == "failure") return slot(ExceptionMember::Failure, symbols.sum(Type::Option, Type::Error));
            if (member.name.text == "taskFailures") return slot(ExceptionMember::TaskFailures, symbols.list(Type::Exception));
            if (member.name.text == "cleanupFailures") return slot(ExceptionMember::CleanupFailures, symbols.list(Type::Exception));
        }
        if (owner == Type::Error) {
            auto slot = [&](ErrorMember field, Type type) { fn.expressions[id].target = static_cast<std::size_t>(field); return type; };
            if (member.name.text == "message") return slot(ErrorMember::Message, Type::String);
            if (member.name.text == "original") return slot(ErrorMember::Original, Type::Any);
            if (member.name.text == "cause") return slot(ErrorMember::Cause, symbols.sum(Type::Option, Type::Error));
            if (member.name.text == "suppressed") return slot(ErrorMember::Suppressed, symbols.list(Type::Error));
        }
        if (owner.kind == Type::Record) {
            auto declaration = module.aggregates[owner.shape].declaration;
            if (auto field = symbols.fields[declaration].find(member.name.text); field != symbols.fields[declaration].end()) {
                fn.expressions[id].target = field->second;
                const auto& record = module.aggregates[owner.shape];
                visible(record.syntax.file, record.syntax.fields[field->second].isPublic, member.name);
                refer(member.name, record.syntax.file, record.syntax.fields[field->second].name.span);
                return record.fields[field->second];
            }
        }
        if (owner.kind == Type::Record || owner.kind == Type::Enum) {
            const auto& properties = symbols.instanceProperties(owner);
            if (auto property = properties.find(member.name.text); property != properties.end()) {
                const auto& getter = symbols.declaration(symbols.callables[property->second]);
                visible(getter.file, getter.isPublic, member.name);
                auto result = declaredCall(property->second, id, Call{member.name, {}, member.receiver}, expected, symbols.instanceArguments(owner));
                fn.expressions[id].callee = Callee::ExtensionProperty;
                return result;
            }
        }
        std::vector<std::pair<std::size_t, std::vector<Type>>> properties;
        for (auto extension : symbols.visibleExtensions[fn.syntax.file]) {
            auto property = symbols.extensionProperties[extension].find(member.name.text);
            if (property == symbols.extensionProperties[extension].end()) continue;
            auto types = symbols.extensionTypes(extension, owner);
            if (types) properties.emplace_back(extension, std::move(*types));
        }
        if (properties.size() > 1) throw at(source, member.name.span, "LYT0019", "扩展属性存在歧义：" + member.name.text);
        if (!properties.empty()) {
            auto [extension, types] = std::move(properties.front());
            const auto& property = symbols.extensionDeclarations[extension].properties[symbols.extensionProperties[extension].at(member.name.text)];
            auto callable = symbols.functionCallables[property.getter];
            Call getter{member.name, {}, member.receiver};
            auto result = declaredCall(callable, id, getter, expected, types);
            fn.expressions[id].callee = Callee::ExtensionProperty;
            return result;
        }
        if (owner.kind == Type::Record || owner.kind == Type::Enum) {
            if (auto method = boundMethodValue(id, member.name, expected, symbols.instanceMethods(owner), symbols.instanceArguments(owner))) return *method;
        }
        throw missingMember(owner, member.name);
    }

    std::vector<std::optional<Type>> argumentHints(ExprId id, const Call& call, const Function& target,
            const std::vector<bool>& checked, std::span<const Type> known, std::optional<Type> expected) const {
        std::vector<std::optional<Type>> inferred(target.typeParameters.size());
        std::copy(known.begin(), known.end(), inferred.begin());
        auto learn = [&](auto&& self, const TypeForm& key, Type type, bool widen) -> void {
            if (key.name.starts_with("$assoc:")) return;
            if (auto param = genericParameter(target, key.name)) {
                if (!inferred[*param]) inferred[*param] = type;
                else if (widen && *param >= known.size()) if (auto common = commonInteger(*inferred[*param], type)) inferred[*param] = *common;
                return;
            }
            if (key.name.starts_with("$dyn:")) {
                for (const auto& binding : key.arguments) if (auto associated = symbols.project(type, key.name + '=' + binding.name.substr(6), 0))
                    self(self, binding.arguments.front(), *associated, false);
                return;
            }
            for (std::size_t part = 0; part < key.arguments.size(); ++part) if (auto value = symbols.project(type, key.name, part)) self(self, key.arguments[part], *value, false);
        };
        auto skip = static_cast<std::size_t>(call.receiver.has_value());
        for (std::size_t prior = 0; prior < checked.size(); ++prior) if (checked[prior]) {
            auto type = fn.expressions[call.arguments[prior].value].type;
            if (type == Type::Never) continue;
            if (call.arguments[prior].spread) type = fn.expressions[call.arguments[prior].value].boxedSpread ? Type{Type::Any} : module.listElements[type.shape];
            learn(learn, symbols.expandAliases(target.parameters[fn.expressions[id].argumentSlots[prior] + skip].type, symbols.sources[target.file]), type, true);
        }
        if (expected && !target.result.text.empty()) learn(learn, symbols.expandAliases(target.result, symbols.sources[target.file]), *expected, false);
        return inferred;
    }

    std::pair<std::vector<Type>, bool> bindGeneric(ExprId id, const Call& call, const Function& target, std::optional<Type> expected, std::span<const Type> ownerTypes = {}, std::span<const Field> fields = {}) {
        auto explicitCount = target.typeParameters.size() - ownerTypes.size();
        if (!call.typeArguments.empty() && call.typeArguments.size() != explicitCount) {
            throw at(source, call.name.span, "LYG0001", call.name.text + " 需要 " + std::to_string(explicitCount) + " 个类型实参");
        }
        std::vector<Type> explicitTypes(ownerTypes.begin(), ownerTypes.end());
        for (const auto& type : call.typeArguments) explicitTypes.push_back(symbols.resolve(fn.syntax, type, variables));
        auto skip = static_cast<std::size_t>(call.receiver.has_value());
        if (target.isAsync && expected) expected = expected->kind == Type::Task ? std::optional(module.taskResults[expected->shape]) : std::nullopt;
        bool exits = functionArguments(id, call, target, [&](std::size_t slot, std::size_t index, const std::vector<bool>& checked) -> std::optional<Type> {
                    const auto& annotation = target.parameters[slot].type;
                    auto form = typeForm(annotation.text);
                    auto resolved = symbols.resolveWith(form, symbols.sources[target.file], annotation.span, target.typeParameters, [&](std::size_t parameter) -> std::optional<Type> {
                        return parameter < explicitTypes.size() ? std::optional(explicitTypes[parameter]) : std::nullopt;
                    });
                    auto expr = call.arguments[index].value;
                    if (!resolved && needsArgumentHint(expr)) {
                        auto known = argumentHints(id, call, target, checked, explicitTypes, expected);
                        auto hint = [&](const TypeForm& item) { return symbols.resolveWith(item, symbols.sources[target.file], annotation.span, target.typeParameters, [&](std::size_t param) { return known[param]; }); };
                        const auto structural = symbols.expandAliases(annotation, symbols.sources[target.file]);
                        const auto& function = structural.name == "Option" && structural.arguments.size() == 1 ? structural.arguments.front() : structural;
                        if (std::holds_alternative<Lambda>(fn.syntax.expressions[expr].node) && functionTypeForm(function.name)) {
                            auto& hints = lambdaHints[expr];
                            hints.receiver = function.name == "$receiverFn";
                            hints.types.clear();
                            for (const auto& part : function.arguments) hints.types.push_back(hint(part));
                        } else resolved = hint(form);
                    }
                    return resolved;
                }, true, fields);
        auto& info = fn.expressions[id];
        std::vector<GenericArgument<Type>> actuals;
        for (std::size_t index = 0; index < call.arguments.size(); ++index) {
            auto expr = call.arguments[index].value;
            auto type = fn.expressions[expr].type;
            if (call.arguments[index].spread && type != Type::Never) type = fn.expressions[expr].boxedSpread ? Type{Type::Any} : module.listElements[type.shape];
            actuals.push_back({info.argumentSlots[index] + skip, type, fn.syntax.expressions[expr].span});
        }
        auto types = inferGenericArguments<Type>(target, call, fn.syntax.expressions[id].span, explicitTypes, actuals, expected, source, [&](Type type) { return typeName(module, type); },
                [&](Type value, const std::string& name, std::size_t slot) { return symbols.project(value, name, slot); }, commonInteger,
                [&](const Identifier& annotation) { return symbols.expandAliases(annotation, symbols.sources[target.file]); });
        symbols.requireBounds(target, types, source, call.name.span);
        for (std::size_t index = 0; index < actuals.size(); ++index) {
            const auto& argument = actuals[index];
            auto type = symbols.resolve(target, target.parameters[argument.slot].type, types);
            auto expr = call.arguments[index].value;
            auto spread = call.arguments[index].spread.has_value();
            if (call.arguments[index].passing == Passing::Value) fitArgument(expr, fn.expressions[expr].type, spread ? symbols.list(type) : type, spread);
            else if (argument.type != type) throw mismatch(module, source, argument.span, type, argument.type);
        }
        return {std::move(types), exits};
    }

    Type genericCall(std::size_t declaration, ExprId id, const Call& call, std::optional<Type> expected, std::span<const Type> ownerTypes, bool onlyArguments) {
        const auto& candidate = symbols.callables[declaration];
        const auto& target = *candidate.generic;
        auto [types, exits] = bindGeneric(id, call, target, expected, ownerTypes);
        if (onlyArguments) return Type::Never;
        if (materializing()) fn.expressions[id].target = symbols.instantiate(declaration, types, source, call.name.span);
        auto result = symbols.resolve(target, symbols.resultAnnotation(candidate, source, call.name.span), types);
        return exits ? Type{Type::Never} : target.isAsync ? symbols.task(result) : result;
    }

    Type declaredCall(std::size_t declaration, ExprId id, const Call& call, std::optional<Type> expected, std::span<const Type> ownerTypes = {}, bool onlyArguments = false) {
        const auto& candidate = symbols.callables[declaration];
        const auto& syntax = symbols.declaration(candidate);
        if (auto cursor = editorArgument(call)) {
            editorCallable(id, call, syntax, ownerTypes, *cursor);
            throw EditorProbeFinished{};
        }
        if (syntax.constant == ConstKind::Value) throw at(source, call.name.span, "LYCT0001", "编译期常量不是函数：" + call.name.text);
        if (!onlyArguments) {
            if (!syntax.initializer) refer(call.name, syntax.file, syntax.name.span);
            fn.calls.push_back({syntax.file, syntax.name.span});
        }
        if (candidate.generic) return genericCall(declaration, id, call, expected, ownerTypes, onlyArguments);
        if (!call.typeArguments.empty()) throw at(source, call.typeArguments.front().span, "LYG0001", "此调用不接受类型实参：" + call.name.text);
        fn.expressions[id].target = candidate.target;
        const auto& target = module.functions[candidate.target];
        bool exits = functionArguments(id, call, target.syntax, [&](auto slot, auto, const auto&) {
            auto type = target.locals[slot].type;
            return target.syntax.parameters[slot].variadic ? module.listElements[type.shape] : type;
        });
        if (onlyArguments) return Type::Never;
        auto result = syntax.result.text.empty() ? symbols.resolve(syntax, symbols.resultAnnotation(candidate, source, call.name.span), {}) : target.result;
        return exits ? Type{Type::Never} : target.syntax.isAsync ? symbols.task(result) : result;
    }

    ArgumentMatch argumentMatch(ExprId id) const {
        const auto& info = fn.expressions[id];
        if (info.conversion) return {MatchKind::User};
        if (info.boxedSpread || (info.sourceType && info.type == Type::Any)) return {MatchKind::Box};
        if (info.sourceType && (info.type == Type::Exception || info.type == Type::Error)) return {MatchKind::Upcast};
        if (info.sourceType) return info.type.kind == Type::Option ? ArgumentMatch{MatchKind::Nullable} : ArgumentMatch{MatchKind::Number, info.type};
        const auto& node = fn.syntax.expressions[id].node;
        if (std::holds_alternative<IntegerLiteral>(node) && info.type != Type::Int) return {MatchKind::Literal, info.type};
        if (const auto* real = std::get_if<RealLiteral>(&node); real && !real->width && info.type != Type::Real) return {MatchKind::Literal, info.type};
        return {MatchKind::Exact};
    }

    OverloadMatch matchOverload(std::size_t index, ExprId id, const Call& call, std::optional<Type> expected,
                                std::span<const Type> ownerTypes, bool rankReceiver = false) {
        const auto& syntax = symbols.declaration(symbols.callables[index]);
        if (rankReceiver && call.receiver) visit(*call.receiver);
        declaredCall(index, id, call, expected, ownerTypes, true);
        OverloadMatch match{index, {}, syntax.typeParameters.size() > symbols.enclosingParameters(syntax),
            !syntax.parameters.empty() && syntax.parameters.back().variadic, fn.expressions[id].omittedDefaults.size()};
        if (rankReceiver && call.receiver) match.arguments.push_back({MatchKind::Exact});
        for (const auto& argument : call.arguments) match.arguments.push_back(argumentMatch(argument.value));
        return match;
    }

    template<class Result>
    std::optional<Result> probeOperator(const auto& check, bool keepTypes = false) {
        struct Trial {
            Symbols::TypeTrial types;
            CheckedFunction body;
            Checker checker;
            explicit Trial(Checker& owner) : types{owner.symbols}, body(owner.fn), checker(owner.trial(body)) {}
        };
        // Nested operators keep their speculative function bodies off the checker stack.
        auto probe = std::make_unique<Trial>(*this);
        try {
            auto result = std::optional<Result>(check(probe->checker));
            probe->types.committed = keepTypes && result.has_value();
            return result;
        } catch (const Diagnostic&) { return {}; }
    }

    std::optional<Type> probeOperatorType(ExprId operand) {
        return probeOperator<Type>([&](Checker& probe) { return probe.inspect(operand, {}); }, true);
    }

    Call operatorCall(std::size_t declaration, Call call) const {
        if (!symbols.declaration(symbols.callables[declaration]).hasReceiver) {
            call.arguments.insert(call.arguments.begin(), Argument{{}, *call.receiver});
            call.receiver.reset();
        }
        return call;
    }

    OperatorChoice rankOperator(ExprId id, Operator operation, const Call& written, std::optional<Type> expected,
                                std::optional<Type> owner, std::span<const std::size_t> candidates, const auto& builtin, bool exactOperands) {
        std::vector<OverloadMatch> matches;
        for (auto index : candidates) {
            auto call = operatorCall(index, written);
            const auto& syntax = symbols.declaration(symbols.callables[index]);
            if (operation == Operator::Invoke && !call.receiver && std::ranges::any_of(written.arguments, [&](const Argument& arg) {
                    return arg.label && arg.label->text == syntax.parameters.front().name.text;
                })) continue;
            auto match = probeOperator<OverloadMatch>([&](Checker& probe) -> std::optional<OverloadMatch> {
                auto ownerTypes = call.receiver ? std::span<const Type>(symbols.instanceArguments(*owner)) : std::span<const Type>{};
                auto match = probe.matchOverload(index, id, call, expected, ownerTypes, true);
                auto exact = [](const ArgumentMatch& argument) { return argument.kind == MatchKind::Exact; };
                if (receiverOperator(operation) && (!exact(match.arguments.front()) || (operation == Operator::Invoke &&
                        !call.receiver && probe.fn.expressions[id].argumentSlots.front() != 0))) return {};
                if (exactOperands && !std::ranges::all_of(match.arguments, exact)) return {};
                return match;
            });
            if (match) matches.push_back(std::move(*match));
        }
        const auto builtinIndex = symbols.callables.size();
        auto builtinMatch = probeOperator<OverloadMatch>([&](Checker& probe) -> std::optional<OverloadMatch> {
            if (!std::optional<Type>(builtin(probe))) return {};
            OverloadMatch match{builtinIndex, {probe.argumentMatch(*written.receiver)}, false, false, 0};
            for (const auto& argument : written.arguments) match.arguments.push_back(probe.argumentMatch(argument.value));
            return match;
        });
        if (builtinMatch) matches.push_back(std::move(*builtinMatch));
        auto name = "operator " + std::string(operatorSpelling(operation));
        auto signature = [&](std::size_t index) {
            if (index == builtinIndex) return name + "（内置）";
            const auto& syntax = symbols.declaration(symbols.callables[index]);
            return symbols.signature(index, syntax.owner ? editorSpelling(symbols.sources[syntax.file], *syntax.owner) + '.' + name : name);
        };
        auto best = bestOverloads(matches);
        if (best.size() != 1) {
            auto error = at(source, written.name.span, "LYT0019", best.empty() ? "没有适用的运算符重载：" + name : "运算符重载存在歧义：" + name);
            auto note = [&](auto index) {
                auto text = signature(index);
                error.message += "\n  " + text;
                if (index != builtinIndex) {
                    const auto& syntax = symbols.declaration(symbols.callables[index]);
                    error.notes.push_back({symbols.sources[syntax.file].userSite(syntax.name.span), std::move(text)});
                }
            };
            if (best.empty()) for (auto index : candidates) note(index);
            else for (auto match : best) note(match->declaration);
            throw error;
        }
        auto selected = best.front()->declaration;
        return selected == builtinIndex ? OperatorChoice{} : OperatorChoice{selected};
    }

    OperatorChoice selectOperator(ExprId id, Operator operation, const Call& written, std::optional<Type> expected,
                                  const auto& builtin, bool exactOperands) {
        Symbols::TypeTrial types{symbols};
        std::array operands{probeOperatorType(*written.receiver), std::optional<Type>{}};
        if (auto owner = operands.front())
            if (auto bound = symbols.boundMember(*owner, operatorName(operation), source, written.name.span))
                return TraitOperator{bound->trait, bound->method, std::move(bound->alternatives)};
        auto count = 1u;
        if (!receiverOperator(operation) && !written.arguments.empty()) {
            operands[1] = probeOperatorType(written.arguments.front().value);
            count = 2;
        }
        auto candidates = symbols.operatorCandidates(operation, std::span(operands).first(count), source);
        if (candidates.empty()) return {};
        return rankOperator(id, operation, written, expected, operands.front(), candidates, builtin, exactOperands);
    }

    Type bindOperator(ExprId id, const Call& written, std::optional<Type> expected, const Trait& trait,
                      const TraitMethod& method, const std::vector<std::string>& alternatives, bool exactOperands) {
        auto owner = visit(*written.receiver);
        if (owner == Type::Never) return owner;
        auto result = interfaceCall(id, written, owner, trait, method, expected, alternatives);
        if (exactOperands && std::ranges::any_of(written.arguments, [&](const Argument& argument) {
                return argumentMatch(argument.value).kind != MatchKind::Exact;
            })) throw at(source, written.name.span, "LYT0019", "复合赋值的 setter 必须使用与 getter 相同的索引和元素类型");
        fn.operatorCalls.insert_or_assign(id, written);
        return result;
    }

    Type callOperator(std::size_t declaration, ExprId id, const Call& written, std::optional<Type> expected) {
        auto call = operatorCall(declaration, written);
        std::span<const Type> ownerTypes;
        if (call.receiver) ownerTypes = symbols.instanceArguments(visit(*call.receiver));
        fn.expressions[id].callee = Callee::Function;
        auto result = declaredCall(declaration, id, call, expected, ownerTypes);
        fn.operatorCalls.insert_or_assign(id, std::move(call));
        return result;
    }

    std::optional<Type> overloadedOperator(ExprId id, Operator operation, const Call& written, std::optional<Type> expected,
                                           const auto& builtin, bool exactOperands = false) {
        if (fn.syntax.builtinOperatorBody || !symbols.operators.contains(operation)) return {};
        symbols.editorBodyEffect |= !probing;
        if (auto found = fn.syntax.operatorBounds.find(id); found != fn.syntax.operatorBounds.end()) {
            const auto& [bound, alternatives] = found->second;
            const auto& trait = symbols.contracts.declaration(bound);
            const auto& method = *std::ranges::find(trait.methods, operation, &TraitMethod::operation);
            return bindOperator(id, written, expected, trait, method, alternatives, exactOperands);
        }
        auto choose = [&]() -> OperatorChoice {
            if (!operatorSearch) return selectOperator(id, operation, written, expected, builtin, exactOperands);
            // Trials can roll back allocated Type IDs. Canonical spellings keep the keys valid across trials.
            OperatorSearch::Key key{id, expected ? std::optional(typeName(module, *expected, true)) : std::nullopt};
            if (auto found = operatorSearch->choices.find(key); found != operatorSearch->choices.end()) return found->second;
            auto choice = selectOperator(id, operation, written, expected, builtin, exactOperands);
            operatorSearch->choices.emplace(std::move(key), choice);
            return choice;
        };
        auto choice = choose();
        if (auto bound = std::get_if<TraitOperator>(&choice)) {
            auto& info = fn.expressions[id];
            info.boundTrait = bound->trait->name.text;
            info.alternateTraits = bound->alternatives;
            return bindOperator(id, written, expected, *bound->trait, *bound->method, bound->alternatives, exactOperands);
        }
        if (auto declaration = std::get_if<std::size_t>(&choice)) return callOperator(*declaration, id, written, expected);
        return {};
    }

    std::size_t selectOverloadWith(ExprId id, const Call& call, std::optional<Type> expected, std::span<const std::size_t> candidates, const auto& ownerTypes) {
        if (auto cursor = editorArgument(call)) {
            for (auto declaration : candidates)
                editorCallable(id, call, symbols.declaration(symbols.callables[declaration]), ownerTypes(declaration), *cursor);
            throw EditorProbeFinished{};
        }
        if (candidates.size() == 1) return candidates.front();
        auto site = fn.syntax.expressions[id].span;
        std::vector<OverloadMatch> matches;
        std::vector<std::pair<std::size_t, std::string>> rejected;
        for (auto index : candidates) {
            Symbols::TypeTrial transaction{symbols};
            auto body = fn;
            auto checker = trial(body);
            try {
                matches.push_back(checker.matchOverload(index, id, call, expected, ownerTypes(index)));
            } catch (const Diagnostic& error) {
                rejected.emplace_back(index, error.message);
            }
        }
        if (matches.empty()) {
            auto error = at(source, site, "LYT0019", "没有适用的重载：" + call.name.text);
            for (const auto& [index, reason] : rejected) error.message += "\n  " + symbols.signature(index, call.name.text) + "：" + reason;
            throw error;
        }
        auto best = bestOverloads(matches);
        if (best.size() == 1) return best.front()->declaration;
        auto error = at(source, site, "LYT0019", "调用存在重载歧义：" + call.name.text);
        for (const auto* match : best) {
            auto signature = symbols.signature(match->declaration, call.name.text);
            error.message += "\n  " + signature;
            std::string conversions;
            for (std::size_t index = 0; index < match->arguments.size(); ++index) if (match->arguments[index].kind != MatchKind::Exact)
                conversions += (conversions.empty() ? "" : "、") + std::to_string(index + 1);
            if (!conversions.empty()) error.message += "，需适配的实参：" + conversions;
            const auto& declaration = symbols.declaration(symbols.callables[match->declaration]);
            error.notes.push_back({symbols.sources[declaration.file].userSite(declaration.name.span), std::move(signature)});
        }
        throw error;
    }

    std::size_t selectOverload(ExprId id, const Call& call, std::optional<Type> expected, std::span<const std::size_t> candidates, std::span<const Type> ownerTypes = {}) {
        return selectOverloadWith(id, call, expected, candidates, [&](std::size_t) { return ownerTypes; });
    }

    std::optional<Type> extensionCall(ExprId id, const Call& call, Type receiver, std::optional<Type> expected) {
        std::vector<std::size_t> candidates;
        std::map<std::size_t, std::vector<Type>> receiverTypes;
        for (bool core : {true, false}) {
            for (auto index : symbols.visibleExtensions[fn.syntax.file]) {
                const auto& group = symbols.extensionDeclarations[index];
                if ((symbols.sources[group.file].moduleId == coreModule) != core) continue;
                const auto& members = symbols.extensionMethods[index];
                auto found = members.find(call.name.text);
                if (found == members.end()) continue;
                auto types = symbols.extensionTypes(index, receiver);
                if (!types) continue;
                receiverTypes.emplace(index, std::move(*types));
                candidates.insert(candidates.end(), found->second.begin(), found->second.end());
            }
            if (!candidates.empty()) break;
        }
        if (candidates.empty()) return {};
        auto types = [&](std::size_t declaration) -> std::span<const Type> {
            const auto& group = symbols.declaration(symbols.callables[declaration]).extensionGroup;
            return receiverTypes.at(symbols.extensions.at(group->text));
        };
        auto selected = selectOverloadWith(id, call, expected, candidates, types);
        return declaredCall(selected, id, call, expected, types(selected));
    }

    Type interfaceCall(ExprId id, const Call& call, Type owner, const Trait& trait, const TraitMethod& method, std::optional<Type> expected,
                       std::span<const std::string> alternatives = {}) {
        auto signature = symbols.requirement(trait, method);
        auto ownerTypes = symbols.requirementTypes(owner, trait, source, call.name.span);
        if (!method.staticMember) {
            signature.parameters.insert(signature.parameters.begin(), Parameter{{"$this", {}}, {"$Self", {}}});
            signature.hasReceiver = true;
        }
        if (auto cursor = editorArgument(call)) {
            editorCallable(id, call, signature, ownerTypes, *cursor);
            throw EditorProbeFinished{};
        }
        auto [types, exits] = bindGeneric(id, call, signature, expected, ownerTypes);
        auto arguments = std::span<const Type>(types).subspan(ownerTypes.size());
        auto& info = fn.expressions[id];
        refer(call.name, trait.file, method.name.span);
        auto result = symbols.resolve(signature, method.result, types);
        if (owner.kind != Type::Variable && materializing()) {
            auto useDynamic = [&](const TraitMethod& implementation) {
                symbols.editorBodyEffect = true;
                const auto& methods = symbols.interfaceTrait(owner).methods;
                info.callee = Callee::Dynamic;
                info.dynamicMethod = DynamicMethodKey{owner, static_cast<std::size_t>(&implementation - methods.data()), {arguments.begin(), arguments.end()}};
                info.interfaceAsync = method.asynchronous;
            };
            if (owner.kind == Type::Dyn) {
                if (const auto* implementation = symbols.interfaceMethod(owner, trait, method, source, call.name.span)) useDynamic(*implementation);
            }
            if (!info.dynamicMethod) {
                auto implementation = symbols.traitTarget(owner, trait, method, arguments, source, fn.syntax.file, call.name.span);
                const TraitMethod* fallback = method.defaultFunction ? &method : nullptr;
                bool ambiguous = false;
                for (const auto& constraint : alternatives) {
                    const auto& alternate = symbols.contracts.declaration(constraint);
                    const auto& member = *findRequirement(alternate, method.name.text, method.staticMember);
                    if (!implementation) implementation = symbols.traitTarget(owner, alternate, member, arguments, source, fn.syntax.file, call.name.span);
                    if (member.defaultFunction) { ambiguous |= fallback != nullptr; fallback = &member; }
                }
                if (implementation) info.target = *implementation;
                else if (ambiguous) throw at(source, call.name.span, "LYG0006", "调用有多个适用的 trait 默认实现：" + call.name.text);
                else if (fallback) info.target = symbols.traitDefault(owner, *fallback, arguments, source, call.name.span);
                else throw at(source, call.name.span, "LYG0005", "缺少满足约束的可见方法：" + call.name.text);
                if (method.operation) {
                    const auto& target = module.functions[info.target].syntax;
                    if (!target.builtinOperatorBody) fn.calls.push_back({target.file, target.name.span});
                }
            }
        }
        return exits ? Type{Type::Never} : method.asynchronous ? symbols.task(result) : result;
    }

    Type infer(ExprId id, const Call& call, std::optional<Type> expected, bool) {
        if ((call.receiver || call.typeOwner) && atEditorProbe(call.name))
            editorMembers(call.receiver, call.typeOwner ? &*call.typeOwner : nullptr, call.name.span);
        auto& info = fn.expressions[id];
        auto noTypeArgs = [&] { if (!call.typeArguments.empty()) throw at(source, call.typeArguments.front().span, "LYG0001", "此调用不接受类型实参：" + call.name.text); };
        auto invokeOperator = [&](Type type) -> std::optional<Type> {
            if (type == Type::Never || type.kind == Type::Closure || !symbols.operators.contains(Operator::Invoke)) return {};
            auto value = call.function ? *call.function : invocationValues.at(id);
            auto site = call.invocation.begin != call.invocation.end ? call.invocation : call.name.span;
            return overloadedOperator(id, Operator::Invoke, {{"()", site}, call.arguments, value, call.typeArguments}, expected,
                [](Checker&) { return std::optional<Type>{}; });
        };
        auto invoke = [&](Type type) -> Type {
            info.callee = Callee::Indirect;
            if (type == Type::Never) return type;
            if (type.kind != Type::Closure) throw at(source, call.name.span, "LYT0015", "此值不能调用，实际是 " + typeName(module, type));
            noTypeArgs();
            const auto& shape = module.signatures[type.shape];
            info.callableType = type;
            for (const auto& argument : call.arguments) if (argument.label) throw at(source, argument.label->span, "LYT0002", "函数类型没有形参名，请按位置传参");
            return arguments(id, call, shape.parameters.size(), [](auto) { return ""; }, [&](auto slot) { return shape.parameters[slot]; }) ? Type{Type::Never} : shape.result;
        };
        if (call.function) {
            if (symbols.operators.contains(Operator::Invoke))
                if (auto type = probeOperatorType(*call.function)) if (auto result = invokeOperator(*type)) return *result;
            return invoke(visit(*call.function));
        }
        const auto& key = call.name.linked.empty() ? call.name.text : call.name.linked;
        if (!call.receiver && !call.typeOwner) if (auto local = lookupLocal(call.name)) {
            auto type = fn.locals[*local].type;
            if (auto fact = present.find(*local); fact != present.end() && fact->second) type = *fact->second;
            if (auto result = invokeOperator(type)) return *result;
            return invoke(readLocal(id, call.name, *local));
        }
        if (key.starts_with(pendingTypedDeclaration)) throw at(source, call.name.span, "LYM0004", "编译期阶段环：类型查询依赖尚未生成的类型宏声明：" + call.name.text);
        if (call.name.moduleAlias) throw at(source, call.name.span, "LYN0003", "模块不是函数；请用点号访问公开声明：" + call.name.text);
        auto builtinType = [&](std::string_view name) { return symbols.resolve(source, Identifier{std::string(name), call.name.span}); };
        auto builtinArguments = [&](const BuiltinCallRule& rule, auto&& expect) {
            return arguments(id, call, rule.arity(), [&](auto slot) { return rule.parameters[slot].first; }, expect);
        };
        auto fixedBuiltin = [&](const BuiltinCallRule& rule) -> Type {
            noTypeArgs();
            if (rule.context == "unsafe") requireUnsafe(call.name.span);
            info.callee = rule.callee;
            if (rule.arity() == 0 && !call.arguments.empty()) {
                auto qualified = rule.owner.empty() ? std::string(rule.name) : std::string(rule.owner) + '.' + std::string(rule.name);
                throw at(source, call.name.span, "LYT0002", qualified + " 不接收实参");
            }
            if (builtinArguments(rule, [&](auto slot) { return builtinType(rule.parameters[slot].second); })) return Type::Never;
            return builtinType(rule.result);
        };
        if (call.receiver && !call.typeOwner) {
            const auto* qualifier = std::get_if<Identifier>(&fn.syntax.expressions[*call.receiver].node);
            auto builtin = qualifier && !lookupLocal(*qualifier) && !implicitMember(*qualifier) ? std::string_view(linkedName(*qualifier)) : std::string_view{};
            auto rule = builtinCall(call.name.text, builtin);
            if (!builtin.empty() && rule && rule->generics.empty()) return fixedBuiltin(*rule);
            if (rule && rule->callee == Callee::CallbackRegister) {
                noTypeArgs();
                requireUnsafe(call.name.span);
                if (call.arguments.empty() || call.arguments.size() > 2 || call.arguments.front().label ||
                    std::ranges::any_of(call.arguments, [](const auto& arg) { return arg.spread || arg.trailing; }) ||
                    (call.arguments.size() == 2 && call.arguments[1].label && call.arguments[1].label->text != rule->parameters[1].first))
                    throw at(source, call.name.span, "LYF0002", "写作 CCallback.register(callback, fallback: value)；Unit 回调不传 fallback");
                info.callee = Callee::CallbackRegister;
                auto callback = visit(call.arguments.front().value);
                info.argumentSlots.push_back(0);
                if (callback == Type::Never) return callback;
                const auto site = fn.syntax.expressions[call.arguments.front().value].span;
                if (callback.kind != Type::Closure) throw at(source, site, "LYF0002", "C 回调需要同步函数值");
                const auto& shape = module.signatures[callback.shape];
                if (!std::ranges::all_of(shape.parameters, callbackAbiType) || (shape.result != Type::Unit && !callbackAbiType(shape.result)))
                    throw at(source, site, "LYF0002", "C 回调仅支持同步函数、数值、Bool、CPtr 和 Unit 返回值");
                if (call.arguments.size() != (shape.result == Type::Unit ? 1u : 2u))
                    throw at(source, call.name.span, "LYF0002", "非 Unit 回调必须提供异常时返回给 C 的 fallback；Unit 回调不接收 fallback");
                info.callableType = callback;
                if (call.arguments.size() == 2) {
                    info.argumentSlots.push_back(1);
                    if (visit(call.arguments[1].value, shape.result) == Type::Never) return Type::Never;
                }
                return Type::CCallback;
            }
        }
        auto rule = !call.receiver && !call.typeOwner ? builtinCall(key) : nullptr;
        std::size_t declaration;
        std::vector<Type> qualifierTypes;
        std::span<const Type> ownerTypes;
        if (call.typeOwner) {
            const auto& qualifier = *call.typeOwner;
            const auto& name = linkedName(qualifier.name);
            if (call.boundTrait) {
                auto owner = symbols.resolve(fn.syntax, {variables.empty() ? name : qualifier.name.text, qualifier.name.span}, variables);
                const auto& trait = symbols.contracts.declaration(*call.boundTrait);
                return interfaceCall(id, call, owner, trait, *findRequirement(trait, call.name.text, true), expected, call.alternateTraits);
            }
            if (auto parameter = genericParameter(fn.syntax, qualifier.name.text);
                parameter && !qualifier.moduleReceiver && source.typeReferenceAt(qualifier.name.span).empty()) {
                if (!qualifier.arguments.empty()) throw at(source, qualifier.name.span, "LYG0001", "类型形参不接收类型实参");
                refer(qualifier.name, fn.syntax.file, fn.syntax.typeParameters[*parameter].span, EditorKind::TypeParameter);
                auto owner = variables[*parameter];
                if (auto method = symbols.boundMember(owner, call.name.text, source, call.name.span, true)) {
                    info.boundTrait = method->trait->name.text;
                    info.alternateTraits = std::move(method->alternatives);
                    return interfaceCall(id, call, owner, *method->trait, *method->method, expected);
                }
                throw at(source, call.name.span, "LYG0005", qualifier.name.text + " 的约束缺少静态方法：" + call.name.text);
            }
            auto record = symbols.records.find(name), item = symbols.enums.find(name), alias = symbols.aliases.find(name);
            if (item != symbols.enums.end() && symbols.variants[item->second].contains(call.name.text))
                return variant(id, qualifier, call, expected);
            auto& arguments = qualifierTypes;
            for (const auto& type : qualifier.arguments) arguments.push_back(symbols.resolve(fn.syntax, type, variables));
            const Overloads* statics;
            bool genericOwner, instanceMember;
            auto nominal = [&](const auto& definition, const Overloads& methods, bool alreadyHasInstanceMember, auto instantiate) {
                refer(qualifier.name, definition.file, definition.name.span);
                genericOwner = !definition.typeParameters.empty();
                instanceMember = alreadyHasInstanceMember || methods.contains(call.name.text);
                if (!arguments.empty()) ownerTypes = symbols.instanceArguments(instantiate());
            };
            if (record != symbols.records.end()) {
                auto owner = record->second;
                statics = &symbols.staticMethods[owner];
                nominal(symbols.recordDeclarations[owner], symbols.methods[owner],
                    symbols.fields[owner].contains(call.name.text) || symbols.properties[owner].contains(call.name.text),
                    [&] { return symbols.recordType(owner, std::move(arguments), source, qualifier.name.span); });
            } else if (item != symbols.enums.end()) {
                auto owner = item->second;
                statics = &symbols.enumStaticMethods[owner];
                nominal(symbols.enumDeclarations[owner], symbols.enumMethods[owner], symbols.enumProperties[owner].contains(call.name.text),
                    [&] { return symbols.enumType(owner, std::move(arguments), source, qualifier.name.span); });
            } else if (alias != symbols.aliases.end()) {
                const auto& definition = symbols.aliasDeclarations[alias->second];
                refer(qualifier.name, definition.file, definition.name.span);
                if (arguments.size() != definition.typeParameters.size())
                    throw at(source, qualifier.name.span, "LYG0001", "先为静态方法所属的类型别名指定类型实参");
                auto owner = symbols.resolveAlias(definition, arguments, source, qualifier.name.span).value();
                statics = &symbols.typeMethods(owner);
                genericOwner = false;
                instanceMember = false;
                if (owner.kind == Type::Enum || owner.kind == Type::Record) {
                    instanceMember = symbols.instanceProperties(owner).contains(call.name.text) || symbols.instanceMethods(owner).contains(call.name.text) ||
                        (owner.kind == Type::Record && symbols.fields[module.aggregates[owner.shape].declaration].contains(call.name.text));
                    ownerTypes = symbols.instanceArguments(owner);
                } else {
                    if (statics->empty()) throw at(source, qualifier.name.span, "LYT0003", "此类型没有静态成员：" + qualifier.name.text);
                    arguments = symbols.memberTypeArguments(owner);
                    ownerTypes = arguments;
                }
            } else if (auto builtin = symbols.attachedBuiltinMethods(name)) {
                auto arity = builtinAttachment(module, name)->arity;
                if (!arguments.empty() && arguments.size() != arity)
                    throw at(source, qualifier.name.span, "LYG0001", "静态方法所属内置类型的类型实参数量不符");
                statics = builtin;
                ownerTypes = arguments;
                genericOwner = arity != 0;
                instanceMember = false;
            } else {
                throw at(source, qualifier.name.span, "LYT0003", "静态方法需要可见的 struct、class 或 enum 类型");
            }
            auto member = statics->find(call.name.text);
            if (member == statics->end()) {
                if (instanceMember)
                    throw at(source, call.name.span, "LYT0018", "实例成员需要对象接收者：" + call.name.text);
                auto error = at(source, call.name.span, "LYN0001", "找不到静态方法：" + call.name.text);
                noteInactiveMember(error, name, call.name.text);
                throw error;
            }
            if (qualifier.arguments.empty() && !call.typeArguments.empty() && genericOwner) {
                throw at(source, call.name.span, "LYG0001", "显式指定静态方法的类型实参时，先指定所属类型的类型实参，例如 Box<Int>.make<String>(...)");
            }
            auto candidates = symbols.visibleCandidates(member->second, source);
            if (candidates.empty()) throw at(source, call.name.span, "LYN0003", "此成员是模块私有的：" + call.name.text);
            declaration = selectOverload(id, call, expected, candidates, ownerTypes);
        } else if (call.receiver) {
            auto owner = visit(*call.receiver);
            if (owner == Type::Never) return owner;
            bool privateMember = false;
            if (call.boundTrait && owner.kind != Type::Variable && !valueConstraint(*call.boundTrait)) {
                const auto& trait = symbols.contracts.declaration(*call.boundTrait);
                const auto& method = *findRequirement(trait, call.name.text);
                return interfaceCall(id, call, owner, trait, method, expected, call.alternateTraits);
            }
            if (auto builtin = symbols.builtinMember(owner, call.name.text, true)) {
                noTypeArgs();
                if (builtin->context == Symbols::MemberContext::Unsafe) requireUnsafe(call.name.span);
                if (builtin->context == Symbols::MemberContext::AsyncBody && !inAsync())
                    throw at(source, call.name.span, "LYT0008", "Task.cancel() 只能在异步执行体中调用，不能在同步 lambda、blocking 或 defer 中调用");
                info.callee = builtin->callee;
                if (info.callee == Callee::FailureInfo || (info.callee == Callee::SumUnwrap && owner.kind == Type::Result))
                    info.errorDisplay = displayError(module.sumTypes[owner.shape].failure, call.name.span, false, info.callee == Callee::FailureInfo);
                const auto& shape = builtin->shape;
                return arguments(id, call, shape.parameters.size(), [&](auto slot) -> std::string_view { return shape.labels[slot]; },
                    [&](auto slot) { return shape.parameters[slot]; }) ? Type{Type::Never} : shape.result;
            }
            if (source.moduleId == coreModule && owner.kind == Type::Result && (key == "carryFailure" || key == "remapFailure")) {
                if (call.typeArguments.size() != 1) throw at(source, call.name.span, "LYG0001", "此调用需要一个类型实参");
                auto input = module.sumTypes[owner.shape];
                auto replacement = symbols.resolve(fn.syntax, call.typeArguments.front(), variables);
                bool remap = key == "remapFailure";
                info.callee = remap ? Callee::RemapFailure : Callee::CarryFailure;
                if (remap) info.errorDisplay = displayError(input.failure, call.name.span, false, false);
                if (arguments(id, call, remap ? 1 : 0, [](auto) { return "error"; }, [&](auto) { return replacement; })) return Type::Never;
                return remap ? symbols.sum(Type::Result, input.success, replacement) : symbols.sum(Type::Result, replacement, input.failure);
            }
            auto valueMember = [&](ValueOperation operation) {
                bool equality = operation == ValueOperation::Equal;
                noTypeArgs();
                auto exits = arguments(id, call, operation != ValueOperation::Hash ? 1u : 0u, [](auto) { return "other"; }, [&](auto) { return owner; });
                requireValueOperation(owner, operation, call.name.span);
                info.callee = equality ? Callee::ValueEqual : operation == ValueOperation::Hash ? Callee::ValueHash : Callee::ValueCompare;
                if (owner.kind == Type::Variable) info.boundTrait = valueConstraintName(operation);
                return exits ? Type{Type::Never} : equality ? Type::Bool : Type::Int;
            };
            auto capability = [&]() -> std::optional<ValueOperation> {
                for (auto operation : {ValueOperation::Equal, ValueOperation::Hash, ValueOperation::Compare})
                    if (call.name.text == valueMethodName(operation)) return operation;
                return {};
            }();
            if (owner.kind == Type::Variable) {
                auto constraints = symbols.contracts.constraints(owner);
                if (capability && std::ranges::any_of(constraints, [&](const auto& name) {
                        return name == valueConstraintName(*capability) || (*capability == ValueOperation::Equal && name == "Ord");
                    })) return valueMember(*capability);
                if (auto method = symbols.boundMember(owner, call.name.text, source, call.name.span)) {
                    info.boundTrait = method->trait->name.text;
                    info.alternateTraits = std::move(method->alternatives);
                    return interfaceCall(id, call, owner, *method->trait, *method->method, expected);
                }
            }
            if (owner.kind == Type::Dyn) {
                const auto& trait = symbols.interfaceTrait(owner);
                auto declaration = findRequirement(trait, call.name.text);
                if (declaration != trait.methods.end()) return interfaceCall(id, call, owner, trait, *declaration, expected);
            }
            if (call.boundTrait) if (auto operation = valueConstraint(*call.boundTrait)) return valueMember(*operation);
            auto staticMember = symbols.typeMethods(owner).contains(call.name.text);
            if (owner.kind == Type::Record || owner.kind == Type::Enum) {
                ownerTypes = symbols.instanceArguments(owner);
                if (owner.kind == Type::Record) {
                    const auto& decl = module.aggregates[owner.shape];
                    const auto& fields = symbols.fields[decl.declaration];
                    if (auto field = fields.find(call.name.text); field != fields.end()) {
                        visible(decl.syntax.file, decl.syntax.fields[field->second].isPublic, call.name);
                        if (auto result = invokeOperator(decl.fields[field->second])) return *result;
                        refer(call.name, decl.syntax.file, decl.syntax.fields[field->second].name.span);
                        info.target = field->second;
                        return invoke(decl.fields[info.target]);
                    }
                }
                if (symbols.instanceProperties(owner).contains(call.name.text))
                    throw at(source, call.name.span, "LYT0018", "只读属性不使用调用括号：" + call.name.text);
                const auto& methods = symbols.instanceMethods(owner);
                if (auto member = methods.find(call.name.text); member != methods.end()) {
                    auto candidates = symbols.visibleCandidates(member->second, source);
                    if (!candidates.empty()) return declaredCall(selectOverload(id, call, expected, candidates, ownerTypes), id, call, expected, ownerTypes);
                    privateMember = true;
                }
            }
            if (capability && !privateMember && !staticMember) return valueMember(*capability);
            if (auto result = extensionCall(id, call, owner, expected)) return *result;
            if (privateMember) throw at(source, call.name.span, "LYN0003", "此成员是模块私有的：" + call.name.text);
            if (staticMember) throw at(source, call.name.span, "LYT0018", "静态方法必须通过类型名调用：" + call.name.text);
            throw missingMember(owner, call.name);
        } else if (auto tag = sumTag(key); tag && *tag != SumTag::None) {
            noTypeArgs();
            if (call.arguments.size() != 1 || call.arguments[0].label || call.arguments[0].spread) throw at(source, call.name.span, "LYT0002", call.name.text + " 需要一个位置实参");
            auto kind = optionTag(*tag) ? Type::Option : Type::Result;
            if (expected && expected->kind == Type::Option && kind == Type::Result) expected = module.sumTypes[expected->shape].success;
            if (expected && expected->kind != kind) expected.reset();
            if (!expected && kind == Type::Result) throw at(source, call.name.span, "LYT0010", call.name.text + " 需要明确的 Result 目标类型");
            std::optional<Type> payload;
            if (expected) payload = successTag(*tag) ? module.sumTypes[expected->shape].success : module.sumTypes[expected->shape].failure;
            auto value = visit(call.arguments[0].value, payload);
            info.callee = Callee::Sum;
            info.target = static_cast<std::size_t>(*tag);
            info.argumentSlots.push_back(0);
            if (value == Type::Never) return value;
            return expected ? *expected : symbols.sum(kind, value);
        } else if (rule && rule->callee == Callee::ChannelCreate) {
            std::optional<Type> type;
            if (call.typeArguments.size() == 1) type = symbols.channel(symbols.resolve(fn.syntax, call.typeArguments.front(), variables));
            else if (call.typeArguments.empty()) {
                if (expected && expected->kind == Type::Option) expected = module.sumTypes[expected->shape].success;
                if (expected && expected->kind == Type::Channel) type = expected;
            }
            if (!type) throw at(source, call.name.span, "LYG0001", "Channel 需要一个类型实参或明确的 Channel<T> 目标类型");
            info.callee = Callee::ChannelCreate;
            return builtinArguments(*rule, [&](auto slot) { return builtinType(rule->parameters[slot].second); }) ? Type{Type::Never} : *type;
        } else if (rule && rule->callee == Callee::Sleep) {
            return fixedBuiltin(*rule);
        } else if (rule && rule->callee == Callee::LocalKey) {
            if (!call.arguments.empty()) throw at(source, call.name.span, "LYT0002", "TaskLocal 不接收值实参");
            info.callee = Callee::LocalKey;
            if (call.typeArguments.size() == 1) return symbols.taskLocal(symbols.resolve(fn.syntax, call.typeArguments.front(), variables));
            if (call.typeArguments.empty()) {
                if (expected && expected->kind == Type::Option) expected = module.sumTypes[expected->shape].success;
                if (expected && expected->kind == Type::TaskLocal) return *expected;
            }
            throw at(source, call.name.span, "LYG0001", "TaskLocal 需要一个类型实参或明确的 TaskLocal<T> 目标类型");
        } else if (rule && rule->callee == Callee::WithLocal) {
            noTypeArgs();
            if (call.arguments.size() != rule->arity() || std::ranges::any_of(call.arguments, [](const Argument& item) { return item.label || item.spread || item.trailing; }))
                throw at(source, call.name.span, "LYT0002", "withLocal 写作 withLocal(key, value, task)");
            auto key = visit(call.arguments[0].value);
            if (key == Type::Never) return key;
            if (key.kind != Type::TaskLocal) throw at(source, fn.syntax.expressions[call.arguments[0].value].span, "LYT0008", "withLocal 的第一个实参需要 TaskLocal<T>");
            auto value = visit(call.arguments[1].value, module.taskLocalValues[key.shape]);
            auto task = visit(call.arguments[2].value, expected && expected->kind == Type::Task ? expected : std::nullopt);
            if (task != Type::Never && task.kind != Type::Task) throw at(source, fn.syntax.expressions[call.arguments[2].value].span, "LYT0008", "withLocal 的第三个实参需要冷 Task 或已启动的 Task");
            info.callee = Callee::WithLocal;
            info.argumentSlots = {0, 1, 2};
            return value == Type::Never ? value : task;
        } else if (rule && rule->callee == Callee::BusinessError) {
            noTypeArgs();
            if (call.arguments.empty() || call.arguments.size() > 2) throw at(source, call.name.span, "LYT0002", "Error 需要 value 及可选的 cause 实参");
            info.callee = Callee::BusinessError;
            auto cause = symbols.sum(Type::Option, Type::Error);
            if (arguments(id, call, call.arguments.size(), [&](auto slot) { return rule->parameters[slot].first; }, [&](auto slot) -> std::optional<Type> { return slot ? std::optional(cause) : std::nullopt; })) return Type::Never;
            auto value = call.arguments[std::ranges::find(info.argumentSlots, 0) - info.argumentSlots.begin()].value;
            auto type = fn.expressions[value].type;
            if (type == Type::Error) throw at(source, fn.syntax.expressions[value].span, "LYE0003", "已有 Error 值无需再次包装");
            info.errorDisplay = displayError(type, fn.syntax.expressions[value].span, true);
            return Type::Error;
        } else if (auto exception = builtinException(key)) {
            noTypeArgs();
            info.callee = Callee::Exception;
            return arguments(id, call, 1, [](auto) { return "message"; }, [](auto) { return Type{Type::String}; }) ? Type{Type::Never} : *exception;
        } else if (auto named = symbols.exceptionTypes.find(key); named != symbols.exceptionTypes.end()) {
            noTypeArgs();
            const auto& type = module.exceptions[named->second];
            refer(call.name, type.file, type.name.span);
            info.callee = Callee::Exception;
            return arguments(id, call, 1, [](auto) { return "message"; }, [](auto) { return Type{Type::String}; }) ? Type{Type::Never} : Type{Type::Exception, named->second + firstDeclaredException};
        } else if (rule && rule->callee == Callee::Print) {
            noTypeArgs();
            info.callee = Callee::Print;
            bool exits = builtinArguments(*rule, [](auto) { return std::nullopt; });
            auto arg = call.arguments.front().value;
            auto type = fn.expressions[arg].type;
            if (!exits && !builtInDisplay(type)) throw at(source, fn.syntax.expressions[arg].span, "LYT0001", "print 需要数值、Bool、Char 或 String，实际是 " + typeName(module, type));
            return exits ? Type{Type::Never} : builtinType(rule->result);
        } else if (rule && rule->callee == Callee::FreezeList) {
            if (call.typeArguments.size() > 1) throw at(source, call.name.span, "LYG0001", "FrozenList 只接受一个类型实参");
            if (expected && expected->kind == Type::Option) expected = module.sumTypes[expected->shape].success;
            std::optional<Type> element;
            if (!call.typeArguments.empty()) element = symbols.resolve(fn.syntax, call.typeArguments.front(), variables);
            else if (expected && expected->kind == Type::FrozenList) element = module.listElements[expected->shape];
            info.callee = Callee::FreezeList;
            if (builtinArguments(*rule, [&](auto) -> std::optional<Type> { return element ? std::optional(symbols.list(*element)) : std::nullopt; }))
                return Type::Never;
            auto value = call.arguments.front().value;
            auto items = fn.expressions[value].type;
            if (items.kind != Type::List) throw at(source, fn.syntax.expressions[value].span, "LYT0014", "FrozenList 需要 List，实际是 " + typeName(module, items));
            return symbols.frozenList(module.listElements[items.shape]);
        } else if (rule && rule->callee == Callee::AwaitOutcome) {
            noTypeArgs();
            if (!inAsync()) throw at(source, call.name.span, "LYT0008", "awaitOutcome 只能在异步执行体中调用");
            std::optional<Type> hint;
            if (expected && expected->kind == Type::Enum && module.enums[expected->shape].syntax.name.text == "TaskOutcome")
                hint = symbols.task(module.enums[expected->shape].arguments.front());
            info.callee = Callee::AwaitOutcome;
            if (builtinArguments(*rule, [&](auto) { return hint; })) return Type::Never;
            auto value = call.arguments.front().value;
            auto task = fn.expressions[value].type;
            if (task.kind != Type::Task) throw at(source, fn.syntax.expressions[value].span, "LYT0008", "awaitOutcome 需要 Task，实际是 " + typeName(module, task));
            return symbols.enumType(symbols.enums.at("TaskOutcome"), {module.taskResults[task.shape]}, source, call.name.span);
        } else if (rule && rule->callee == Callee::Collect) {
            return fixedBuiltin(*rule);
        } else if (auto record = symbols.records.find(key); record != symbols.records.end()) {
            const auto& decl = symbols.recordDeclarations[record->second];
            refer(call.name, decl.file, decl.name.span);
            if (expected && expected->kind == Type::Option) expected = module.sumTypes[expected->shape].success;
            if (auto initializer = symbols.initializers[record->second]) {
                declaration = *initializer;
                const auto& ctor = symbols.declaration(symbols.callables[declaration]);
                visible(ctor.file, ctor.isPublic, call.name);
            } else {
                info.callee = Callee::Constructor;
                auto signature = constructorSignature(decl);
                if (auto cursor = editorArgument(call)) {
                    editorCallable(id, call, signature, {}, *cursor, decl.fields);
                    throw EditorProbeFinished{};
                }
                Type type;
                bool exits;
                if (!decl.typeParameters.empty()) {
                    auto bound = bindGeneric(id, call, signature, expected, {}, decl.fields);
                    type = symbols.recordType(record->second, std::move(bound.first), source, call.name.span);
                    exits = bound.second;
                } else {
                    noTypeArgs();
                    type = symbols.recordType(record->second, {}, source, call.name.span);
                    exits = functionArguments(id, call, signature, [&](auto slot, auto, const auto&) { return module.aggregates[type.shape].fields[slot]; }, false, decl.fields);
                }
                for (std::size_t index = 0; index < call.arguments.size(); ++index) {
                    const auto& field = decl.fields[info.argumentSlots[index]];
                    visible(decl.file, field.isPublic, call.arguments[index].label.value_or(call.name));
                }
                info.target = type.shape;
                if (materializing() && !info.omittedDefaults.empty()) symbols.bindFieldDefaults(type, info.omittedDefaults, source, call.name.span);
                return exits ? Type{Type::Never} : type;
            }
        } else {
            auto candidates = symbols.visibleFunctions(source, call.name);
            if (candidates.empty()) throw missingName(source, call.name.span, "LYN0001", "找不到函数：" + call.name.text, MissingNameKind::Call, call.name.text);
            const auto& candidate = symbols.declaration(symbols.callables[candidates.front()]);
            if (candidate.constant == ConstKind::Value && symbols.operators.contains(Operator::Invoke)) {
                auto type = symbols.resolve(candidate, candidate.result, {});
                if (auto result = invokeOperator(type)) return *result;
            }
            declaration = selectOverload(id, call, expected, candidates);
        }
        return declaredCall(declaration, id, call, expected, ownerTypes);
    }

    Type infer(ExprId, const TaskOp& op, std::optional<Type> expected, bool) {
        if (!inAsync()) throw at(source, op.site, "LYT0008", "await 和 spawn 只能在异步执行体中使用，不能用于同步 lambda、blocking 或 defer");
        auto operand = inspect(op.operand, op.spawn || !expected ? expected : std::optional(symbols.task(*expected)));
        if (operand.kind == Type::Never) return operand;
        if (operand.kind != Type::Task) throw at(source, fn.syntax.expressions[op.operand].span, "LYT0008", "此处需要 Task，实际是 " + typeName(module, operand));
        return op.spawn ? operand : module.taskResults[operand.shape];
    }

    Type infer(ExprId id, const Select& selection, std::optional<Type> expected, bool discard) {
        if (!inAsync()) throw at(source, selection.site, "LYT0008", "await select 只能在异步执行体中使用");
        std::vector<Type> outcomes;
        for (const auto& arm : selection.arms) {
            auto task = inspect(arm.operation, {});
            auto callee = fn.expressions[arm.operation].callee;
            const auto* operation = std::get_if<Call>(&fn.syntax.expressions[arm.operation].node);
            if (!operation || (callee != Callee::ChannelSend && callee != Callee::Sleep &&
                    (callee != Callee::ChannelReceive || operation->name.text != "receive")))
                throw at(source, fn.syntax.expressions[arm.operation].span, "LYT0008", "select 分支必须直接调用 Channel.send、Channel.receive 或 sleepMs");
            if (task == Type::Never) return task;
            outcomes.push_back(module.taskResults[task.shape]);
        }
        auto entry = present;
        auto& slots = fn.expressions[id].selectSlots;
        std::optional<Type> result;
        std::optional<Facts> exits;
        for (std::size_t index = 0; index < selection.arms.size(); ++index) {
            const auto& arm = selection.arms[index];
            present = entry;
            scopes.emplace_back();
            slots.emplace_back();
            if (arm.binding) {
                auto slot = fn.locals.size();
                fn.locals.push_back({outcomes[index], false, currentWorker()});
                declare(*arm.binding, slot);
                slots.back() = slot;
            }
            auto value = yield(arm.value, discard ? std::nullopt : expected, discard, collecting(id));
            if (value != Type::Never) {
                if (!result) result = discard ? Type::Unit : value;
                exits = exits ? bothPaths(*exits, present) : present;
            }
            scopes.pop_back();
        }
        present = exits.value_or(std::move(entry));
        return result.value_or(Type::Never);
    }

    Type taskBlock(ExprId id, ExprId bodyId, std::optional<Type> hint) {
        workers.push_back({id, fn.locals.size(), hint});
        auto previous = std::exchange(loops, {});
        auto entry = present;
        if (!hint) hint = probeJoin(bodyId, true).value_or(Type::Never);
        workers.back().result = hint;
        visit(bodyId, hint);
        workers.pop_back();
        present = std::move(entry);
        loops = std::move(previous);
        return *hint;
    }

    Type infer(ExprId id, const Blocking& worker, std::optional<Type> expected, bool) {
        auto hint = expected && expected->kind == Type::Task ? std::optional(module.taskResults[expected->shape]) : std::nullopt;
        return symbols.task(taskBlock(id, worker.body, hint));
    }

    Type infer(ExprId id, const AsyncBlock& block, std::optional<Type> expected, bool discard) {
        if (block.kind != AsyncBlock::Cold && !inAsync()) throw at(source, block.site, "LYT0008", "taskGroup 和 parallel 只能在异步执行体中使用");
        if (block.kind == AsyncBlock::Group) return taskBlock(id, block.body, discard ? std::nullopt : expected);
        auto hint = expected && expected->kind == Type::Task ? std::optional(module.taskResults[expected->shape]) : std::nullopt;
        return symbols.task(taskBlock(id, block.body, hint));
    }

    Type infer(ExprId id, const Deferred& cleanup, auto, bool) {
        auto owner = currentWorker();
        if (std::ranges::find(fn.cleanupOwners, owner) == fn.cleanupOwners.end()) fn.cleanupOwners.push_back(owner);
        workers.push_back({id, fn.locals.size(), Type{Type::Unit}});
        auto previous = std::exchange(loops, {});
        auto entry = present;
        visit(cleanup.body, {}, true);
        present = std::move(entry);
        loops = std::move(previous);
        workers.pop_back();
        return Type::Unit;
    }

    void rejectReferenceArguments(const Call& call) const {
        for (const auto& argument : call.arguments) if (argument.passing != Passing::Value)
            throw at(source, fn.syntax.expressions[argument.value].span, "LYT0022", "in/ref 实参需要直接调用有对应形参的同步函数或方法");
    }

    bool stablePlace(ExprId id) const {
        const auto& node = fn.syntax.expressions[id].node;
        const auto& info = fn.expressions[id];
        if (info.narrowed || info.constantRef || info.callableType) return false;
        if (std::holds_alternative<Identifier>(node) || std::holds_alternative<This>(node)) return true;
        const auto* member = std::get_if<Member>(&node);
        return member && fn.expressions[member->receiver].type.kind == Type::Record && info.callee == Callee::Function && stablePlace(member->receiver);
    }

    Type referenceArgument(const Argument& argument) {
        auto id = argument.value;
        auto type = inspect(id, {});
        auto& info = fn.expressions[id];
        if (info.narrowed && std::holds_alternative<Identifier>(fn.syntax.expressions[id].node)) {
            info.narrowed.reset();
            type = info.type = fn.locals[info.target].type;
        }
        auto site = fn.syntax.expressions[id].span;
        if (!stablePlace(id)) throw at(source, site, "LYT0022", "in/ref 需要局部绑定或稳定的字段位置，不能传临时值、计算属性或列表下标");
        if (argument.passing == Passing::Ref && !writable(id)) throw at(source, site, "LYT0022", "ref 需要可写位置；只读位置可用于 in 形参");
        return type;
    }

    bool writable(ExprId id) const {
        const auto& expr = fn.syntax.expressions[id];
        if (auto index = std::get_if<Index>(&expr.node)) return fn.expressions[index->receiver].type.kind == Type::List;
        if (std::holds_alternative<Identifier>(expr.node)) {
            const auto& info = fn.expressions[id];
            return !info.callableType && !info.constantRef && fn.locals[info.target].writable;
        }
        if (auto member = std::get_if<Member>(&expr.node)) {
            if (fn.expressions[id].callee == Callee::ExtensionProperty || fn.expressions[id].callee == Callee::BoundMethod) return false;
            auto type = fn.expressions[member->receiver].type;
            if (type.kind != Type::Record) return false;
            const auto& owner = module.aggregates[type.shape].syntax;
            return owner.fields[fn.expressions[id].target].writable && (owner.reference || writable(member->receiver));
        }
        return false;
    }

    Type infer(ExprId id, const Unary& unary, std::optional<Type> expected, bool) {
        auto operation = unary.op == Op::Not ? Operator::Not : unary.op == Op::Complement ? Operator::Complement : Operator::Negate;
        if (auto type = overloadedOperator(id, operation, {{std::string(operatorSpelling(operation)), unary.site}, {}, unary.operand}, expected,
                [&](Checker& checker) { return checker.builtinUnary(unary, expected); })) return *type;
        return builtinUnary(unary, expected);
    }

    Type builtinUnary(const Unary& unary, std::optional<Type> expected) {
        if (unary.op == Op::Not) return visit(unary.operand, Type::Bool);
        auto hint = numericHint(expected);
        auto type = inspect(unary.operand, unary.op == Op::Complement && hint && !integerType(*hint) ? std::nullopt : hint);
        if (unary.op == Op::Complement) {
            if (integerType(type) || type == Type::Never) return type;
            throw at(source, unary.site, "LYT0006", "按位取反需要定宽整数");
        }
        if (type == Type::Never || type.kind == Type::Int || type.kind == Type::Real) return type;
        if (type.kind == Type::UInt) throw at(source, unary.site, "LYT0006", "无符号整数不能取负");
        return fit(unary.operand, type, hint && hint->kind != Type::UInt ? *hint : Type{Type::Int});
    }

    Type shiftCount(ExprId id, Span site) {
        auto count = visit(id);
        if (!integerType(count) && count != Type::Never) throw at(source, site, "LYT0006", "位移量需要整数");
        return count;
    }

    Type infer(ExprId id, const RangeValue& range, std::optional<Type> expected, bool) {
        auto operation = range.inclusive ? Operator::ClosedRange : Operator::OpenRange;
        if (auto type = overloadedOperator(id, operation, {{std::string(operatorSpelling(operation)), range.site}, {{{}, range.end}}, range.start}, expected,
                [&](Checker& checker) { return checker.builtinRange(range); })) return *type;
        return builtinRange(range);
    }

    Type builtinRange(const RangeValue& range) {
        auto start = visit(range.start, Type::Int);
        auto end = visit(range.end, Type::Int);
        return start == Type::Never || end == Type::Never ? Type{Type::Never} : Type{Type::IntRange};
    }

    Type infer(ExprId id, const Binary& binary, std::optional<Type> expected, bool) {
        if (assignment(binary.op)) return assign(id, binary);
        if (overloadableBinary(binary.op)) {
            auto operation = binaryOperator(binary.op);
            if (auto type = overloadedOperator(id, operation, {{std::string(operatorSpelling(operation)), binary.site}, {{{}, binary.right}}, binary.left}, expected,
                    [&](Checker& checker) { return checker.builtinBinary(binary, expected); })) return *type;
        }
        return builtinBinary(binary, expected);
    }

    Type infer(ExprId id, SavedOperand, auto, bool) {
        const auto& info = fn.expressions[id];
        return info.sourceType.value_or(info.type);
    }

    Type assignIndex(ExprId id, const Binary& binary, const Index& index, const AssignmentExpressions& slots) {
        auto owner = visit(index.receiver);
        auto reference = owner.kind == Type::List || (owner.kind == Type::Record && module.aggregates[owner.shape].syntax.reference);
        if (owner.kind == Type::Variable) {
            const auto setter = symbols.boundMember(owner, operatorName(Operator::IndexSet), source, binary.site);
            if (setter->shape.result != owner && setter->shape.result != Type::Unit)
                throw at(source, binary.site, "LYT0019", "索引写入约束必须返回 Self 或 Unit");
            reference = setter->shape.result == Type::Unit;
        }
        CheckedAssignment plan{{}, {}, {}, *slots.setter};
        if (reference) plan.inputs.push_back({index.receiver, slots.receiver});
        else {
            if (!writable(index.receiver))
                throw at(source, fn.syntax.expressions[index.receiver].span, "LYT0004", "值类型索引写入需要可写的接收者");
            plan.place = index.receiver;
            plan.snapshot = slots.receiver;
        }
        fn.expressions[slots.receiver].type = owner;
        auto offset = index.offset;
        auto assigned = binary.right;
        if (slots.calculation) {
            auto item = visit(slots.getter);
            if (item == Type::Never) {
                visit(binary.right);
                plan.result = slots.getter;
                fn.operatorAssignments.emplace(id, std::move(plan));
                return Type::Never;
            }
            auto selected = fn.operatorCalls.find(slots.getter);
            if (selected == fn.operatorCalls.end())
                throw at(source, index.site, "LYT0004", "索引复合赋值需要可见的索引读取运算符");
            auto& getter = selected->second;
            getter.arguments[getter.receiver ? 0 : 1].value = slots.offset;
            fn.expressions[slots.offset].type = fn.expressions[index.offset].type;
            fn.expressions[slots.previous].type = item;
            fn.expressions[slots.updated].type = item;
            plan.inputs.push_back({index.offset, slots.offset});
            plan.inputs.push_back({slots.getter, slots.previous});
            auto result = visit(*slots.calculation, item);
            if (result == Type::Never) {
                plan.result = *slots.calculation;
                fn.operatorAssignments.emplace(id, std::move(plan));
                return Type::Never;
            }
            plan.inputs.push_back({*slots.calculation, slots.updated});
            offset = slots.offset;
            assigned = slots.updated;
        }
        auto result = overloadedOperator(*slots.setter, Operator::IndexSet,
            {{"[]=", binary.site}, {{{}, offset}, {{}, assigned}}, slots.receiver}, {},
            [](Checker&) { return std::optional<Type>{}; }, slots.calculation.has_value());
        if (!result) throw at(source, binary.site, "LYT0004", "类型没有可见的索引写入运算符：" + typeName(module, owner));
        fn.expressions[*slots.setter].type = *result;
        fn.operatorAssignments.emplace(id, std::move(plan));
        return *result == Type::Never ? Type::Never : Type::Unit;
    }

    Type assign(ExprId id, const Binary& binary) {
        auto prepared = assignmentExpressions.find(id);
        const auto& place = fn.syntax.expressions[binary.left];
        if (prepared != assignmentExpressions.end() && prepared->second.setter) {
            const auto& index = std::get<Index>(place.node);
            if (auto owner = probeOperatorType(index.receiver); owner && (symbols.operatorModule(*owner) ||
                    fn.syntax.operatorBounds.contains(*prepared->second.setter) ||
                    symbols.boundMember(*owner, operatorName(Operator::IndexSet), source, binary.site)))
                return assignIndex(id, binary, index, prepared->second);
        }
        auto type = visit(binary.left);
        if (type == Type::Never) { visit(binary.right); return type; }
        auto* member = std::get_if<Member>(&place.node);
        bool initialize = fn.syntax.initializer && workers.empty() && binary.op == Op::Set && member &&
            fn.expressions[binary.left].callee != Callee::BoundMethod && fn.expressions[binary.left].callee != Callee::ExtensionProperty &&
            std::holds_alternative<This>(fn.syntax.expressions[member->receiver].node);
        if (!initialize && !writable(binary.left)) throw at(source, place.span, "LYT0004", "不能给此位置赋值；需要 var 绑定或可写字段");
        if (prepared != assignmentExpressions.end() && prepared->second.calculation) {
            const auto& slots = prepared->second;
            auto nominal = [&](Type type) { return symbols.operatorModule(type) != nullptr; };
            if (nominal(type) || type.kind == Type::Variable || fn.syntax.operatorBounds.contains(*slots.calculation) ||
                    nominal(probeOperatorType(binary.right).value_or(Type::Unit))) {
                fn.expressions[slots.previous].type = type;
                auto result = visit(*slots.calculation, type);
                fn.operatorAssignments.emplace(id, CheckedAssignment{binary.left, slots.previous, {}, *slots.calculation});
                return result == Type::Never ? Type::Never : Type::Unit;
            }
        }
        if (binary.op != Op::Set && bitwise(compoundOperator(binary.op))) {
            if (!integerType(type)) throw at(source, binary.site, "LYT0006", "位运算需要定宽整数");
            auto value = shift(compoundOperator(binary.op)) ? shiftCount(binary.right, binary.site) : inspect(binary.right, type);
            if (value == Type::Never) return value;
            if (!shift(compoundOperator(binary.op)) && !losslessNumber(value, type))
                throw mismatch(module, source, fn.syntax.expressions[binary.right].span, type, value);
            if (!shift(compoundOperator(binary.op))) fit(binary.right, value, type);
            return Type::Unit;
        }
        if (binary.op != Op::Set && !numericType(type) && !(binary.op == Op::AddSet && (type == Type::String || type == Type::Bytes)))
            throw mismatch(module, source, place.span, Type::Int, type);
        return visit(binary.right, type) == Type::Never ? Type::Never : Type::Unit;
    }

    Type builtinBinary(const Binary& binary, std::optional<Type> expected) {
        if (shift(binary.op)) {
            auto hint = numericHint(expected);
            auto left = inspect(binary.left, hint && integerType(*hint) ? hint : std::nullopt);
            auto right = shiftCount(binary.right, binary.site);
            if (left == Type::Never || right == Type::Never) return Type::Never;
            if (!integerType(left)) throw at(source, binary.site, "LYT0006", "位移需要定宽整数");
            return left;
        }
        if (binary.op == Op::And || binary.op == Op::Or) {
            auto type = visit(binary.left, Type::Bool);
            auto entry = present;
            auto takesRight = binary.op == Op::And;
            present.merge(conditionFacts(binary.left, takesRight));
            auto right = visit(binary.right, Type::Bool);
            entry.merge(conditionFacts(binary.left, !takesRight));
            present = right == Type::Never ? std::move(entry) : bothPaths(present, entry);
            return type;
        }
        bool equality = binary.op == Op::Eq || binary.op == Op::Ne;
        bool emptyLeft = std::holds_alternative<EmptyOption>(fn.syntax.expressions[binary.left].node);
        bool emptyRight = std::holds_alternative<EmptyOption>(fn.syntax.expressions[binary.right].node);
        if ((equality || ordering(binary.op)) && (emptyLeft || emptyRight)) {
            auto other = inspectOption(emptyLeft ? binary.right : binary.left);
            if (other == Type::Never) return other;
            visit(emptyLeft ? binary.left : binary.right, other);
            if (!equality) requireValueOperation(other, ValueOperation::Compare, binary.site);
            return Type::Bool;
        }
        auto hint = binary.op > Op::Ge ? numericHint(expected) : std::nullopt;
        if (bitwise(binary.op) && hint && !integerType(*hint)) hint.reset();
        auto integerLiteral = [&](ExprId id) { return std::holds_alternative<IntegerLiteral>(fn.syntax.expressions[id].node); };
        auto realLiteral = [&](ExprId id) { return std::get_if<RealLiteral>(&fn.syntax.expressions[id].node); };
        auto contextual = [&](ExprId id) { auto* real = realLiteral(id); return integerLiteral(id) || (real && !real->width); };
        Type left, right;
        if (contextual(binary.left) && (!contextual(binary.right) || (integerLiteral(binary.left) && realLiteral(binary.right)))) {
            right = inspect(binary.right, hint.value_or(integerLiteral(binary.left) ? Type::Int : Type::Real));
            left = inspect(binary.left, numericType(right) ? std::optional(right) : hint);
        } else {
            left = inspect(binary.left, hint);
            auto rightHint = numericType(left) && !contextual(binary.right) ? std::nullopt : left == Type::Never ? hint : std::optional(left);
            right = inspect(binary.right, rightHint);
        }
        if (left == Type::Never || right == Type::Never) return Type::Never;
        if (bitwise(binary.op) && (!integerType(left) || !integerType(right)))
            throw at(source, binary.site, "LYT0006", "位运算需要定宽整数");
        if (numericType(left) || (numericType(right) && !equality)) {
            if (!numericType(left)) left = fit(binary.left, left, right);
            if (!numericType(right)) right = fit(binary.right, right, left);
            auto common = commonInteger(left, right);
            if (left.kind == Type::Real && right.kind == Type::Real) common = number(Type::Real, std::max(numberWidth(left), numberWidth(right)));
            if (!common) {
                auto error = at(source, binary.site, "LYT0001", numberName(left) + " 与 " + numberName(right) + " 没有共同的无损数值类型");
                error.hint = "请显式转换其中一个操作数。";
                throw error;
            }
            fit(binary.left, left, *common);
            fit(binary.right, right, *common);
            return binary.op <= Op::Ge ? Type{Type::Bool} : *common;
        }
        if (equality && left.kind == Type::Exception && right.kind == Type::Exception) {
            fit(binary.left, left, Type::Exception);
            fit(binary.right, right, Type::Exception);
            return Type::Bool;
        }
        right = fit(binary.right, right, left);
        if (equality) requireValueOperation(left, ValueOperation::Equal, binary.site);
        if (ordering(binary.op)) {
            requireValueOperation(left, ValueOperation::Compare, binary.site);
            return Type::Bool;
        }
        if (binary.op == Op::Add && (left == Type::String || left == Type::Bytes)) return left;
        if (!equality) throw mismatch(module, source, binary.site, Type::Int, left);
        return Type::Bool;
    }

    Type infer(ExprId id, const Block& block, std::optional<Type> expected, bool discard) {
        if (block.cfgWithoutElse) {
            if (!discard && expected != Type::Unit)
                throw at(source, *block.cfgWithoutElse, "LYCFG0002", "值位置的 #if 需要 else 分支");
            discard = true;
            expected.reset();
        }
        if (id != fn.syntax.body) scopes.emplace_back();
        auto* values = collecting(id);
        auto entered = reachable;
        bool live = true;
        Type type = Type::Unit;
        Span site = block.end;
        bool semiFix = false;
        for (const auto& statement : block.statements) {
            bool tail = !discard && &statement == &block.statements.back() && !statement.semicolon && live;
            reachable = entered && live;
            auto value = yield(statement.expression, tail ? expected : std::nullopt, !tail, tail ? values : nullptr);
            if (id == fn.syntax.body) indexReferences();
            live &= value != Type::Never;
            type = statement.semicolon ? Type::Unit : value;
            site = statement.semicolon.value_or(fn.syntax.expressions[statement.expression].span);
            semiFix = statement.semicolon && expected == value;
        }
        reachable = entered;
        if (id != fn.syntax.body) scopes.pop_back();
        if (!live) return Type::Never;
        if (values && (block.statements.empty() || block.statements.back().semicolon)) values->types.emplace_back(Type::Unit, site);
        if (expected && *expected != type) {
            auto error = mismatch(module, source, site, *expected, type);
            if (semiFix) {
                error.hint = "去掉末尾分号，让最后的表达式成为返回值。";
                error.removeTailSemicolon = !error.generated;
            }
            throw error;
        }
        return discard ? Type::Unit : type;
    }

    Type infer(ExprId id, const UnsafeBlock& block, std::optional<Type> expected, bool discard) {
        ++unsafeDepth;
        auto result = yield(block.body, expected, discard, collecting(id));
        --unsafeDepth;
        return result;
    }

    Type infer(ExprId id, const Conditional& branch, std::optional<Type> expected, bool discard) {
        auto condition = visit(branch.condition, Type::Bool);
        if (!branch.no && !discard && expected != Type::Unit) throw at(source, fn.syntax.expressions[id].span, "LYT0005", "值位置的 if 需要 else 分支");
        bool ignore = discard || !branch.no;
        auto entry = present;
        auto* values = condition == Type::Never ? nullptr : collecting(id);
        present.merge(conditionFacts(branch.condition, true));
        auto yes = yield(branch.yes, ignore ? std::nullopt : expected, ignore, values);
        auto yesFacts = std::exchange(present, std::move(entry));
        present.merge(conditionFacts(branch.condition, false));
        auto no = branch.no ? yield(*branch.no, ignore ? std::nullopt : expected, ignore, values) : Type::Unit;
        if (condition == Type::Never || (yes == Type::Never && no == Type::Never)) return Type::Never;
        if (no == Type::Never) present = std::move(yesFacts);
        else if (yes != Type::Never) present = bothPaths(present, yesFacts);
        return ignore ? Type::Unit : yes == Type::Never ? no : yes;
    }

    Type infer(ExprId id, const Return& ret, std::optional<Type>, bool) {
        if (fn.syntax.initializer && workers.empty()) {
            if (ret.value) throw at(source, fn.syntax.expressions[id].span, "LYT0017", "init 只能用不带值的 return；构造结果始终是 this");
            return Type::Never;
        }
        auto target = returnType();
        if (!target) {
            auto* values = workers.empty() ? inferredReturn : workers.back().returns;
            if (reachable && values && values->owner == this) {
                if (ret.value) yield(*ret.value, {}, false, values);
                else values->types.emplace_back(Type::Unit, fn.syntax.expressions[id].span);
            }
            return Type::Never;
        }
        auto value = ret.value ? visit(*ret.value, target) : Type{Type::Unit};
        if (target && value != Type::Never && *target != value) throw mismatch(module, source, fn.syntax.expressions[id].span, *target, value);
        return Type::Never;
    }

    void checkLoopBody(ExprId id, ExprId body, const std::optional<Identifier>& label) {
        if (label) refer(*label, fn.syntax.file, label->span, EditorKind::Label);
        loops.push_back({id, label ? &*label : nullptr});
        visit(body, {}, true);
        loops.pop_back();
    }

    Type infer(ExprId id, const While& loop, auto, bool) {
        auto condition = loop.pattern ? (optionPattern(*loop.pattern) ? inspectOption(loop.condition) : visit(loop.condition)) : visit(loop.condition, Type::Bool);
        if (condition == Type::Never) return condition;
        auto entry = present;
        auto local = loop.pattern && condition.kind == Type::Option ? stableLocal(loop.condition, Type::Option) : std::nullopt;
        scopes.emplace_back();
        if (loop.pattern) {
            auto& pattern = fn.expressions[id].patterns.emplace_back(checkPattern(*loop.pattern, condition));
            if (local) {
                auto some = matchesTag(pattern, SumTag::Some);
                if (some != matchesTag(pattern, SumTag::None)) present[*local] = some ? std::optional(module.sumTypes[condition.shape].success) : std::nullopt;
            }
        } else present.merge(conditionFacts(loop.condition, true));
        checkLoopBody(id, loop.body, loop.label);
        present = std::move(entry);
        scopes.pop_back();
        return Type::Unit;
    }

    struct IterationMethod { Type result; std::optional<std::size_t> function; };

    IterationMethod iterationMethod(Type owner, const std::string& name, Span site, bool asynchronous, bool opening) {
        auto signatureMatches = [&](const RequiredMethod& shape) {
            return shape.parameters.empty() && (asynchronous && !opening ? shape.asynchronous || shape.result.kind == Type::Task : !shape.asynchronous);
        };
        auto resultType = [&](const RequiredMethod& shape) { return shape.asynchronous ? symbols.task(shape.result) : shape.result; };
        if (auto builtin = symbols.builtinMember(owner, name); builtin && signatureMatches(builtin->shape)) {
            std::optional<std::size_t> function;
            if (materializing()) function = symbols.builtinImplementation(owner, name, *builtin, fn.syntax.file, site);
            return {resultType(builtin->shape), function};
        }
        if (owner.kind == Type::Variable) {
            if (auto method = symbols.boundMember(owner, name, source, site); method && signatureMatches(method->shape))
                return {resultType(method->shape), {}};
        } else if (owner.kind == Type::Record || owner.kind == Type::Enum) {
            auto selected = symbols.shapedMethod(owner, name, source, signatureMatches);
            if (selected) {
                const auto& entry = symbols.callables[selected->first];
                std::optional<std::size_t> function;
                if (materializing()) function = entry.generic ? symbols.instantiate(selected->first, symbols.instanceArguments(owner), source, site) : entry.target;
                return {resultType(selected->second), function};
            }
        }
        auto expected = asynchronous ? (opening ? "可见的同步 asyncIterator()" : "可见的 next(): Task<Option<T>>") :
            (opening ? "可见的同步 iterator()，或使用 List、整数区间" : "可见的同步 next(): Option<T>");
        throw at(source, site, "LYT0014", (asynchronous ? std::string("for await ... in 需要") : std::string("for ... in 需要")) + expected + "，实际是 " + typeName(module, owner));
    }

    Type infer(ExprId id, const For& loop, auto, bool) {
        if (loop.awaitSite && !inAsync()) throw at(source, *loop.awaitSite, "LYT0008", "for await 只能在异步执行体中使用");
        auto input = visit(loop.input);
        auto element = input;
        if (input == Type::Never) return input;
        std::optional<IteratorPlan> methods;
        if (loop.awaitSite) {
            auto site = fn.syntax.expressions[loop.input].span;
            auto iterator = iterationMethod(input, "asyncIterator", site, true, true);
            auto next = iterationMethod(iterator.result, "next", site, true, false);
            auto option = module.taskResults[next.result.shape];
            if (option.kind != Type::Option)
                throw at(source, site, "LYT0014", "for await ... in 的 next() 必须返回 Task<Option<T>>，实际是 " + typeName(module, next.result));
            element = module.sumTypes[option.shape].success;
            if (iterator.function && next.function) methods = IteratorPlan{*iterator.function, *next.function, option};
        } else if (input == Type::IntRange) {
            element = Type::Int;
        } else if (input.kind == Type::List || input.kind == Type::FrozenList) {
            element = module.listElements[input.shape];
        } else if (input == Type::String) {
            element = Type::Char;
        } else if (input == Type::Bytes) {
            element = number(Type::UInt, 8);
        } else {
            auto site = fn.syntax.expressions[loop.input].span;
            auto iterator = iterationMethod(input, "iterator", site, false, true);
            auto next = iterationMethod(iterator.result, "next", site, false, false);
            if (next.result.kind != Type::Option)
                throw at(source, site, "LYT0014", "for ... in 的 next() 必须返回 Option<T>，实际是 " + typeName(module, next.result));
            element = module.sumTypes[next.result.shape].success;
            if (iterator.function && next.function) methods = IteratorPlan{*iterator.function, *next.function};
        }
        scopes.emplace_back();
        fn.expressions[id].iteration = CheckedIteration{element, methods};
        const CheckedPattern* pattern = &fn.expressions[id].patterns.emplace_back(checkPattern(loop.item, element));
        checkExhaustiveness(element, loop.item.span, {&pattern, 1}, PatternUse::Loop);
        auto entry = present;
        checkLoopBody(id, loop.body, loop.label);
        present = std::move(entry);
        scopes.pop_back();
        return Type::Unit;
    }

    Type infer(ExprId id, const Jump& jump, auto, bool) {
        auto loop = loops.rbegin();
        if (jump.label) {
            auto key = localKey(*jump.label);
            loop = std::find_if(loops.rbegin(), loops.rend(), [&](const auto& scope) { return scope.label && localKey(*scope.label) == key; });
            if (loop == loops.rend()) throw at(source, jump.label->span, "LYT0005", "当前执行体中没有包围此处的循环标签：" + jump.label->text);
            refer(*jump.label, fn.syntax.file, loop->label->span, EditorKind::Label);
        } else if (loop == loops.rend()) throw at(source, fn.syntax.expressions[id].span, "LYT0005", "break 和 continue 只可用于循环体");
        fn.expressions[id].target = loop->id;
        return Type::Never;
    }
};

const Identifier& Symbols::resultAnnotation(const Callable& candidate, const Source& use, Span site) {
    const auto& syntax = declaration(candidate);
    if (!syntax.result.text.empty()) return syntax.result;
    if (diagnostics && (syntax.incompleteBody || candidate.failedInference)) throw BlockedAnalysis{};
    if (typeQuery && syntax.incompleteBody) throw at(sources[syntax.file], syntax.name.span, "LYM0004", "待推断的函数体尚未完整解析");
    if (syntax.pendingExpansion) throw at(use, site, "LYM0004", "编译期阶段环：宏依赖的函数需要展开后才能推断返回类型：" + syntax.name.text);
    if (candidate.inferredResult) return *candidate.inferredResult;
    if (candidate.inferring) throw at(use, site, "LYT0020", "递归函数需要标注返回类型：" + declarationSite(syntax));
    candidate.inferring = true;
    std::optional<TypeTrial> transaction;
    if (diagnostics) transaction.emplace(*this);
    try {
        auto body = prepare(syntax, candidate.variables);
        auto checker = Checker{body, sources[syntax.file], module, *this, {}, candidate.variables};
        if (editor && editor->probe) checker.editor = editor;
        auto type = checker.inferResult();
        candidate.inferredResult = Identifier{typeName(module, type, true), syntax.result.span};
        if (transaction) transaction->committed = true;
    } catch (const Diagnostic& error) {
        candidate.inferring = false;
        if (!diagnostics) throw;
        candidate.failedInference = true;
        diagnostics->add(error);
        throw BlockedAnalysis{};
    } catch (const BlockedAnalysis&) {
        candidate.inferring = false;
        candidate.failedInference = true;
        throw;
    } catch (...) {
        candidate.inferring = false;
        throw;
    }
    candidate.inferring = false;
    return *candidate.inferredResult;
}

}

static CheckedModule checkProgram(Module module, const std::vector<Source>& sources, bool requireEntry, MacroExecution* macro, EditorIndex* editor,
    AnalysisDiagnostics* diagnostics, std::map<std::size_t, MacroTypeQuery>* queries = nullptr, BodyCheckSession* bodies = nullptr,
    ReferenceOverloads* reference = nullptr) try {
    if (!module.expansions.empty()) {
        auto& use = module.expansions.front();
        throw at(sources[use.file], use.name.span, "LYM0001", "声明前缀未展开：" + use.name.text);
    }
    CheckedModule checked{};
    if (!diagnostics && !queries) for (const auto& fn : module.functions)
        if (fn.incompleteBody) throw at(sources[fn.file], fn.name.span, "LYM0004", "编译期依赖的函数体未完整解析");
    Symbols symbols{checked, sources, {}, {}, {}, {}, {}, {}, {}, {}};
    symbols.editor = editor;
    symbols.diagnostics = diagnostics;
    symbols.parsed = &module;
    symbols.typeQuery = queries != nullptr;
    auto expose = [&](Type type, const Source& source, Span site) {
        if (auto hidden = hiddenType(checked, type)) throw at(source, site, "LYN0003", "公开签名不能暴露模块私有类型：" + typeName(checked, *hidden));
    };
    auto exposeBounds = [&](const auto& syntax, std::span<const Type> variables) {
        for (const auto& bound : syntax.bounds) {
            if (valueConstraint(bound.trait.text)) continue;
            const auto& trait = *std::ranges::find(module.traits, bound.trait.text, [](const Trait& item) { return item.name.text; });
            if (!trait.isPublic) throw at(sources[syntax.file], bound.trait.span, "LYN0003", "公开签名不能暴露模块私有约束：" + bound.trait.text);
            for (const auto& binding : bound.bindings) {
                auto type = symbols.resolveWith(typeForm(binding.type.text), sources[syntax.file], binding.type.span, syntax.typeParameters,
                    [&](auto slot) { return variables[slot]; }).value();
                expose(type, sources[syntax.file], binding.type.span);
            }
        }
    };
    auto reserveType = [&](const auto& decl, Names& names, std::size_t index) {
        const auto& declaration = decl.name.text;
        auto separator = declaration.rfind("::");
        auto name = std::string_view(declaration).substr(separator == declaration.npos ? 0 : separator + 2);
        if (numberType(name) || builtinException(name)) throw at(sources[decl.file], decl.name.span, "LYN0002", "类型名与内置类型冲突：" + std::string(name));
        for (const auto& item : scalarTypes) {
            if (name == typeName(checked, item.type)) throw at(sources[decl.file], decl.name.span, "LYN0002", "类型名与内置类型冲突：" + std::string(name));
        }
        if (name == "Never" || name == "TaskLocal" || name == "Range" || name == "Eq" || name == "Hash" || name == "Ord" || name == "Channel" || name == "TaskOutcome" ||
            name == "ChannelSendResult" || name == "ChannelReceiveResult" || name == "FrozenList")
            throw at(sources[decl.file], decl.name.span, "LYN0002", "类型名与内置类型冲突：" + std::string(name));
        if (decl.name.text == "print" || decl.name.text == "gcCollect" || !names.emplace(declaration, index).second) throw at(sources[decl.file], decl.name.span, "LYN0002", "类型名称已声明：" + decl.name.text);
    };
    for (auto& decl : module.aggregates) {
        reserveType(decl, symbols.records, symbols.recordDeclarations.size());
        symbols.recordDeclarations.push_back(std::move(decl));
    }
    if (!sources.empty()) {
        builtinEnumerations([&](Enumeration declaration, auto, const auto&) {
            symbols.enums.emplace(declaration.name.text, symbols.enumDeclarations.size());
            symbols.enumDeclarations.push_back(std::move(declaration));
        });
    }
    for (auto& decl : module.enums) {
        if (symbols.records.contains(decl.name.text)) throw at(sources[decl.file], decl.name.span, "LYN0002", "类型名称已声明：" + decl.name.text);
        reserveType(decl, symbols.enums, symbols.enumDeclarations.size());
        symbols.enumDeclarations.push_back(std::move(decl));
    }
    for (auto& decl : module.exceptions) {
        reserveType(decl, symbols.exceptionTypes, checked.exceptions.size());
        checked.exceptions.push_back(std::move(decl));
        const auto& syntax = checked.exceptions.back();
        symbols.indexBinding(syntax.file, syntax.name, EditorKind::Class, Type{Type::Exception, checked.exceptions.size() - 1 + firstDeclaredException});
    }
    for (auto& decl : module.aliases) {
        if (symbols.records.contains(decl.name.text) || symbols.enums.contains(decl.name.text) || symbols.exceptionTypes.contains(decl.name.text))
            throw at(sources[decl.file], decl.name.span, "LYN0002", "类型名称已声明：" + decl.name.text);
        reserveType(decl, symbols.aliases, symbols.aliasDeclarations.size());
        symbols.aliasDeclarations.push_back(std::move(decl));
    }
    symbols.fields.resize(symbols.recordDeclarations.size());
    symbols.methods.resize(symbols.recordDeclarations.size());
    symbols.properties.resize(symbols.recordDeclarations.size());
    symbols.enumMethods.resize(symbols.enumDeclarations.size());
    symbols.staticMethods.resize(symbols.recordDeclarations.size());
    symbols.enumStaticMethods.resize(symbols.enumDeclarations.size());
    symbols.enumProperties.resize(symbols.enumDeclarations.size());
    symbols.initializers.resize(symbols.recordDeclarations.size());
    symbols.variants.resize(symbols.enumDeclarations.size());
    symbols.extensionDeclarations = std::move(module.extensions);
    symbols.extensionMethods.resize(symbols.extensionDeclarations.size());
    symbols.extensionProperties.resize(symbols.extensionDeclarations.size());
    symbols.functionCallables.resize(module.functions.size());
    symbols.visibleExtensions.resize(sources.size());
    for (std::size_t index = 0; index < symbols.extensionDeclarations.size(); ++index) {
        const auto& group = symbols.extensionDeclarations[index];
        reserveType(group, symbols.extensions, index);
        for (std::size_t property = 0; property < group.properties.size(); ++property) {
            const auto& name = group.properties[property].name;
            if (!symbols.extensionProperties[index].emplace(name.text, property).second)
                throw at(sources[group.file], name.span, "LYN0002", "扩展属性重复：" + name.text);
        }
    }
    if (!symbols.extensionDeclarations.empty()) for (std::size_t file = 0; file < sources.size(); ++file) {
        std::set<std::size_t> visible;
        if (!module.importedExtensions.empty()) for (const auto& group : module.importedExtensions[file]) visible.insert(symbols.extensions.at(group));
        for (std::size_t index = 0; index < symbols.extensionDeclarations.size(); ++index) {
            const auto& group = symbols.extensionDeclarations[index];
            const auto& owner = sources[group.file].moduleId;
            if (owner == sources[file].moduleId || (owner == coreModule && group.isPublic)) visible.insert(index);
        }
        symbols.visibleExtensions[file].assign(visible.begin(), visible.end());
    }
    for (const auto& trait : module.traits) {
        const auto& source = sources[trait.file];
        if (symbols.records.contains(trait.name.text) || symbols.enums.contains(trait.name.text) || symbols.aliases.contains(trait.name.text) || symbols.exceptionTypes.contains(trait.name.text)) throw at(source, trait.name.span, "LYN0002", "类型名称已声明：" + trait.name.text);
        symbols.contracts.declare(trait, source);
        for (const auto& method : trait.methods) if (method.operation) symbols.operators.insert(*method.operation);
        symbols.traitNames.emplace(trait.name.text, checked.traits.size());
        checked.traits.push_back(trait);
        symbols.indexBinding(trait.file, trait.name, EditorKind::Trait);
    }
    auto typeVariables = [&](const auto& syntax) {
        std::set<std::string> seen;
        std::vector<Type> variables;
        for (const auto& parameter : syntax.typeParameters) {
            if (!seen.insert(parameter.text).second) throw at(sources[syntax.file], parameter.span, "LYN0002", "类型形参重复：" + parameter.text);
            variables.emplace_back(Type::Variable, checked.variableNames.size());
            checked.variableNames.push_back(parameter.text);
            symbols.indexBinding(syntax.file, parameter, EditorKind::TypeParameter);
        }
        if constexpr (requires { syntax.bounds; }) {
            const auto& source = sources[syntax.file];
            for (const auto& bound : syntax.bounds) {
                auto variable = variables[bound.parameter];
                symbols.contracts.bind(variable, bound.trait, source);
                for (const auto& binding : bound.bindings) {
                    auto hasMember = [&] {
                        if (valueConstraint(bound.trait.text)) return false;
                        const auto& associated = symbols.contracts.declaration(bound.trait.text).associated;
                        return std::ranges::find(associated, binding.member.text, &Identifier::text) != associated.end();
                    };
                    if (!hasMember())
                        throw at(source, binding.member.span, "LYG0007", "约束没有此关联类型：" + binding.member.text);
                    symbols.boundAssociations[{variable, binding.member.text}].push_back({syntax.file, binding.type, syntax.typeParameters, variables});
                }
            }
            for (const auto& bound : syntax.bounds) for (const auto& binding : bound.bindings)
                symbols.projectionType(variables[bound.parameter], binding.member.text, source, binding.member.span);
        }
        return variables;
    };
    for (const auto& trait : module.traits) for (const auto& method : trait.methods) {
        auto signature = symbols.requirement(trait, method);
        auto variables = typeVariables(signature);
        variables.erase(variables.begin(), variables.begin() + trait.associated.size() + 1);
        symbols.methodVariables.emplace(std::tuple(trait.name.text, method.name.text, method.staticMember), std::move(variables));
    }
    for (const auto& alias : symbols.aliasDeclarations) {
        const auto& source = sources[alias.file];
        auto variables = typeVariables(alias);
        auto target = symbols.resolveAlias(alias, variables, source, alias.target.span).value();
        if (alias.isPublic) expose(target, source, alias.target.span);
        symbols.indexBinding(alias.file, alias.name, EditorKind::TypeAlias, target);
    }
    for (std::size_t id = 0; id < symbols.recordDeclarations.size(); ++id) {
        const auto& syntax = symbols.recordDeclarations[id];
        const auto& source = sources[syntax.file];
        std::set<std::string> associated;
        for (const auto& member : syntax.associated)
            if (!associated.insert(member.name.text).second) throw at(source, member.name.span, "LYN0002", "关联类型重复：" + member.name.text);
        for (std::size_t slot = 0; slot < syntax.fields.size(); ++slot) {
            const auto& field = syntax.fields[slot];
            if (!symbols.fields[id].emplace(field.name.text, slot).second) throw at(source, field.name.span, "LYN0002", "字段重复：" + field.name.text);
        }
        auto type = symbols.recordType(id, typeVariables(syntax), source, syntax.name.span);
        symbols.indexBinding(syntax.file, syntax.name, syntax.reference ? EditorKind::Class : EditorKind::Struct, type);
        for (std::size_t slot = 0; slot < syntax.fields.size(); ++slot) {
            const auto& field = syntax.fields[slot];
            symbols.indexBinding(syntax.file, field.name, EditorKind::Field, checked.aggregates[type.shape].fields[slot], field.writable ? 0u : Readonly);
        }
        for (const auto& member : syntax.associated) {
            auto resolved = symbols.projectionType(type, member.name.text, source, member.type.span);
            if (syntax.isPublic && member.isPublic) expose(resolved, source, member.type.span);
            symbols.indexBinding(syntax.file, member.name, EditorKind::TypeAlias, resolved);
        }
        if (syntax.isPublic) {
            exposeBounds(syntax, checked.aggregates[type.shape].arguments);
            for (std::size_t slot = 0; slot < syntax.fields.size(); ++slot) if (syntax.fields[slot].isPublic)
                expose(checked.aggregates[type.shape].fields[slot], source, syntax.fields[slot].type.span);
        }
    }
    for (const auto& trait : module.traits) {
        const auto& source = sources[trait.file];
        for (const auto& item : trait.associated) symbols.indexBinding(trait.file, item, EditorKind::TypeAlias);
        Type owner{Type::Unit};
        if (!trait.associated.empty() || traitUsesSelf(trait)) {
            owner = {Type::Variable, checked.variableNames.size()};
            checked.variableNames.push_back("Self");
            symbols.contracts.bind(owner, trait.name, source);
        }
        for (const auto& method : trait.methods) {
            auto shape = symbols.requiredShape(owner, trait, method, source, method.name.span, symbols.traitMethodVariables(trait, method));
            symbols.indexBinding(trait.file, method.name, EditorKind::Method, shape.result,
                (method.asynchronous ? AsyncFunction : 0u) | (method.staticMember ? StaticMember : 0u));
            for (std::size_t slot = 0; slot < method.parameters.size(); ++slot)
                symbols.indexBinding(trait.file, method.parameters[slot].name, EditorKind::Parameter, shape.parameters[slot], Readonly);
            if (!trait.isPublic) continue;
            expose(shape.result, source, method.result.span);
            for (std::size_t slot = 0; slot < method.parameters.size(); ++slot)
                expose(shape.parameters[slot], source, method.parameters[slot].type.span);
        }
    }
    for (std::size_t id = 0; id < symbols.enumDeclarations.size(); ++id) {
        const auto& syntax = symbols.enumDeclarations[id];
        const auto& source = sources[syntax.file];
        for (std::size_t index = 0; index < syntax.cases.size(); ++index) {
            const auto& entry = syntax.cases[index];
            if (!symbols.variants[id].emplace(entry.name.text, index).second) throw at(source, entry.name.span, "LYN0002", "枚举分支重复：" + entry.name.text);
            std::set<std::string> labels;
            for (const auto& field : entry.fields) {
                if (field.name && !labels.insert(field.name->text).second) throw at(source, field.name->span, "LYN0002", "枚举分支载荷名重复：" + field.name->text);
            }
        }
        auto type = symbols.enumType(id, typeVariables(syntax), source, syntax.name.span);
        symbols.indexBinding(syntax.file, syntax.name, EditorKind::Enum, type);
        for (const auto& entry : syntax.cases) symbols.indexBinding(syntax.file, entry.name, EditorKind::EnumCase, type);
        if (syntax.isPublic) {
            exposeBounds(syntax, checked.enums[type.shape].arguments);
            for (std::size_t index = 0; index < syntax.cases.size(); ++index)
                for (std::size_t slot = 0; slot < syntax.cases[index].fields.size(); ++slot)
                    expose(checked.enums[type.shape].payloads[index][slot], source, syntax.cases[index].fields[slot].type.span);
        }
    }
    for (const auto& group : symbols.extensionDeclarations) {
        const auto& source = sources[group.file];
        auto form = symbols.expandAliases(group.receiver, source);
        std::set<std::string> used;
        auto scan = [&](auto&& self, const TypeForm& nested) -> void {
            if (nested.arguments.empty()) used.insert(nested.name);
            for (const auto& part : nested.arguments) self(self, part);
        };
        scan(scan, form);
        for (const auto& parameter : group.typeParameters) if (!used.contains(parameter.text))
            throw at(source, parameter.span, "LYG0002", "扩展组类型形参必须出现在接收者类型中：" + parameter.text);
        auto variables = typeVariables(group);
        auto receiver = symbols.resolveWith(form, source, group.receiver.span, group.typeParameters, [&](auto slot) { return variables[slot]; }).value();
        symbols.indexBinding(group.file, group.name, EditorKind::Extension);
        if (group.isPublic) {
            exposeBounds(group, variables);
            expose(receiver, source, group.receiver.span);
        }
    }
    auto exposeFunction = [&](const CheckedFunction& function, std::span<const Type> variables = {}) {
        const auto& syntax = function.syntax;
        if (!syntax.isPublic || syntax.conversion) return;
        if (syntax.owner) {
            const auto& name = syntax.owner->text;
            if (auto item = symbols.enums.find(name); item != symbols.enums.end()) {
                if (!symbols.enumDeclarations[item->second].isPublic) return;
            } else if (auto record = symbols.records.find(name); record != symbols.records.end() && !symbols.recordDeclarations[record->second].isPublic) return;
        }
        const auto& source = sources[syntax.file];
        exposeBounds(syntax, variables);
        expose(function.result, source, syntax.result.span);
        for (std::size_t index = 0; index < function.throwsTypes.size(); ++index)
            expose(function.throwsTypes[index], source, syntax.throwsTypes[index].span);
        for (auto slot = static_cast<std::size_t>(syntax.hasReceiver); slot < syntax.parameters.size(); ++slot)
            expose(function.locals[slot].type, source, syntax.parameters[slot].type.span);
    };
    auto addOverload = [&](std::vector<std::size_t>& candidates, const Function& function, const Source& source) {
        auto key = [&](const Function& syntax) { return overloadKey(syntax, [&](const Identifier& annotation) { return symbols.expandAliases(annotation, sources[syntax.file]); }); };
        auto signature = key(function);
        for (auto index : candidates) {
            const auto& prior = symbols.declaration(symbols.callables[index]);
            if (key(prior) == signature) {
                auto error = at(source, function.name.span, "LYN0002", "函数重载的形参类型重复：" + symbols.declarationSite(prior));
                error.notes.push_back({sources[prior.file].userSite(prior.name.span), "同一签名已在此声明"});
                throw error;
            }
        }
        candidates.push_back(symbols.callables.size());
    };
    auto attachmentOwner = [&](const Identifier& name, std::size_t file, auto&& use) {
        const auto& source = sources[file];
        if (auto found = symbols.records.find(name.text); found != symbols.records.end()) {
            const auto& definition = symbols.recordDeclarations[found->second];
            if (sources[definition.file].moduleId == source.moduleId) return use(definition);
        }
        if (auto found = symbols.enums.find(name.text); found != symbols.enums.end()) {
            const auto& definition = symbols.enumDeclarations[found->second];
            if (sources[definition.file].moduleId == source.moduleId) return use(definition);
        }
        throw at(source, name.span, "LYN0003", "attached 的目标必须是本模块直接声明的 struct、class 或 enum：" + name.text);
    };
    auto inheritOwnerBounds = [&](auto& member, const auto& definition, Span site) {
        const auto& source = sources[member.file];
        const auto& parameters = definition.typeParameters;
        std::vector<TypeForm> replacements;
        for (std::size_t index = 0; index < parameters.size(); ++index) replacements.push_back({member.typeParameters[index].text, {}});
        for (auto bound : definition.bounds) {
            for (auto& binding : bound.bindings) {
                auto type = substituteTypeParameters(typeForm(binding.type.text), parameters, replacements);
                binding.type.text = mapTypeNames(type, [](const auto& name) { return name; });
                binding.type.span = site;
            }
            bound.trait.span = site;
            auto written = std::ranges::find_if(member.bounds, [&](const auto& other) {
                return other.parameter == bound.parameter && other.trait.text == bound.trait.text;
            });
            if (written == member.bounds.end()) member.bounds.push_back(std::move(bound));
            else for (auto& binding : bound.bindings) {
                auto found = std::ranges::find(written->bindings, binding.member.text, [](const auto& entry) { return entry.member.text; });
                if (found == written->bindings.end()) written->bindings.push_back(std::move(binding));
                else if (mapTypeNames(symbols.expandAliases(found->type, source), [](const auto& name) { return name; }) !=
                    mapTypeNames(symbols.expandAliases(binding.type, source), [](const auto& name) { return name; }))
                    throw at(source, found->type.span, "LYG0007", "attached 的关联类型约束与原类型冲突：" + binding.member.text);
            }
        }
    };
    auto sdkAttachment = [&](const Identifier& name, std::size_t file) -> std::optional<BuiltinAttachment> {
        if (!isSdkBuiltinAttachment(sources[file], name)) return {};
        return builtinAttachment(checked, name.text);
    };
    for (auto& attachment : module.attachments) {
        auto checkArity = [&](std::size_t arity) {
            if (attachment.typeParameters.size() != arity)
                throw at(sources[attachment.file], attachment.name.span, "LYG0001", "attached 块需要按原类型的顺序声明全部类型形参");
        };
        if (auto builtin = sdkAttachment(attachment.name, attachment.file)) checkArity(builtin->arity);
        else attachmentOwner(attachment.name, attachment.file, [&](const auto& definition) {
            checkArity(definition.typeParameters.size());
            if (!attachment.conformance.empty()) inheritOwnerBounds(attachment, definition, attachment.name.span);
        });
    }
    for (std::size_t functionIndex = 0; functionIndex < module.functions.size(); ++functionIndex) {
        checkAnalysisCancellation();
        auto& function = module.functions[functionIndex];
        const auto& source = sources[function.file];
        auto builtin = function.attached ? sdkAttachment(*function.owner, function.file) : std::nullopt;
        if (function.attached && !builtin) attachmentOwner(*function.owner, function.file, [&](const auto& definition) {
            inheritOwnerBounds(function, definition, function.owner->span);
        });
        auto enumOwner = function.owner ? symbols.enums.find(function.owner->text) : symbols.enums.end();
        auto owner = function.owner && !builtin && enumOwner == symbols.enums.end() ? std::optional(symbols.records.at(function.owner->text)) : std::nullopt;
        auto group = function.extensionGroup ? std::optional(symbols.extensions.at(function.extensionGroup->text)) : std::nullopt;
        if (function.operation) symbols.operators.insert(*function.operation);
        if (builtin) {
            if (function.hasReceiver) throw at(source, function.name.span, "LYP0001", "内置类型的 attached 块只允许静态方法");
            if (builtinCall(function.name.text, function.owner->text))
                throw at(source, function.name.span, "LYN0002", "静态方法与内置方法同名：" + function.name.text);
            addOverload(symbols.builtinStaticMethods[builtin->key][function.name.text], function, source);
        } else if (function.initializer) {
            if (symbols.initializers[*owner]) throw at(source, function.name.span, "LYN0002", "class 只允许一个 init");
            symbols.initializers[*owner] = symbols.callables.size();
        }
        else if (group) {
            if (!function.property) {
                if (symbols.extensionProperties[*group].contains(function.name.text))
                    throw at(source, function.name.span, "LYN0002", "扩展成员名称重复：" + function.name.text);
                addOverload(symbols.extensionMethods[*group][function.name.text], function, source);
            }
        }
        else if (enumOwner != symbols.enums.end()) {
            auto owner = enumOwner->second;
            const auto& name = function.name.text;
            if (!function.hasReceiver) {
                if (auto found = symbols.variants[owner].find(name); found != symbols.variants[owner].end()) {
                    const auto& definition = symbols.enumDeclarations[owner];
                    auto error = at(source, function.name.span, "LYN0002", "静态方法与枚举分支同名：" + name);
                    error.notes.push_back({sources[definition.file].userSite(definition.cases[found->second].name.span), "枚举分支在此声明"});
                    throw error;
                }
                addOverload(symbols.enumStaticMethods[owner][name], function, source);
            } else if (symbols.enumProperties[owner].contains(name) || (function.property && symbols.enumMethods[owner].contains(name))) {
                throw at(source, function.name.span, "LYN0002", "实例成员名已声明：" + name);
            } else if (function.property) symbols.enumProperties[owner].emplace(name, symbols.callables.size());
            else addOverload(symbols.enumMethods[owner][name], function, source);
        }
        else if (owner) {
            const auto& name = function.name.text;
            auto& names = function.hasReceiver ? symbols.methods[*owner] : symbols.staticMethods[*owner];
            if (function.hasReceiver && (symbols.fields[*owner].contains(name) || symbols.properties[*owner].contains(name) || (function.property && names.contains(name))))
                throw at(source, function.name.span, "LYN0002", "实例成员名已声明：" + name);
            if (function.property) symbols.properties[*owner].emplace(name, symbols.callables.size());
            else addOverload(names[name], function, source);
        } else if (function.operation) {
            addOverload(symbols.moduleOperators[{source.moduleId, *function.operation}], function, source);
        } else {
            const auto& name = function.name.text;
            if (symbols.records.contains(name) || symbols.enums.contains(name) || symbols.aliases.contains(name) || symbols.exceptionTypes.contains(name) || name == "print" || name == "gcCollect")
                throw at(source, function.name.span, "LYN0002", "函数名已声明：" + name);
            auto& candidates = symbols.functions[name];
            if (!candidates.empty() && (name == "main" || name.ends_with("::main"))) throw at(source, function.name.span, "LYN0002", "main 不能重载");
            if (!candidates.empty() && (function.constant == ConstKind::Value || symbols.declaration(symbols.callables[candidates.front()]).constant == ConstKind::Value))
                throw at(source, function.name.span, "LYN0002", "常量名已声明：" + name);
            addOverload(candidates, function, source);
        }
        if (!function.typeParameters.empty()) {
            if (!function.owner && !group && requireEntry && function.name.text == "main") throw at(source, function.name.span, "LYG0001", "main 不能声明类型形参");
            auto variables = typeVariables(function);
            symbols.functionCallables[functionIndex] = symbols.callables.size();
            symbols.callables.push_back({0, std::move(function), std::move(variables)});
            continue;
        }
        auto concrete = symbols.prepare(std::move(function));
        exposeFunction(concrete);
        const auto& syntax = concrete.syntax;
        if (!syntax.owner && !group && requireEntry && syntax.name.text == "main") {
            if (!syntax.parameters.empty()) throw at(source, syntax.name.span, "LYT0002", "main 不能接收形参");
            if (concrete.result != Type::Unit && concrete.result != Type::Int) {
                if (!syntax.isAsync) throw at(source, syntax.result.span, "LYT0001", "main 必须返回 Unit 或 Int");
                if (concrete.result != symbols.sum(Type::Result, Type::Unit, Type::String) &&
                    concrete.result != symbols.sum(Type::Result, Type::Unit, Type::Error))
                    throw at(source, syntax.result.span, "LYT0001", "async main 必须返回 Unit、Int、Result<Unit,String> 或 Result<Unit,Error>");
            }
            checked.entry = checked.functions.size();
        }
        symbols.functionCallables[functionIndex] = symbols.callables.size();
        symbols.callables.push_back({checked.functions.size(), {}, {}});
        symbols.addConcrete(std::move(concrete));
    }
    for (const auto& callable : symbols.callables)
        if (symbols.declaration(callable).operation) symbols.validateOperator(callable);
    for (std::size_t index = 0; index < checked.functions.size(); ++index) if (checked.functions[index].syntax.conversion) registerConversion(symbols.conversions, checked, sources, index);
    symbols.boundsReady = true;
    symbols.validateNominalBounds();
    for (const auto& attachment : module.attachments) {
        const auto& source = sources[attachment.file];
        auto types = typeVariables(attachment);
        if (attachment.conformance.empty()) continue;
        auto owner = symbols.resolveWith(typeForm(nominalAnnotation(attachment).text), source, attachment.name.span,
            attachment.typeParameters, [&](auto slot) { return types[slot]; }).value();
        types.push_back(owner);
        for (const auto& bound : attachment.conformance) if (!valueConstraint(bound.trait.text) && !symbols.traitNames.contains(bound.trait.text))
            throw missingName(source, bound.trait.span, "LYG0005", "找不到结构约束 trait：" + bound.trait.text, MissingNameKind::Constraint, bound.trait.text);
        const auto site = attachment.model.value_or(SourceAnchor{attachment.file, attachment.name.span});
        try {
            symbols.requireBounds(attachment.conformance, attachment.file, types, sources[site.file], site.span, attachment.typeParameters);
        } catch (Diagnostic& error) {
            if (attachment.model) {
                error.generated = source.generatedSite(attachment.name.span);
                if (const auto* definition = source.macroSite(attachment.name.span)) error.notes.push_back({*definition, "派生宏在此声明"});
            }
            throw;
        }
    }
    if (queries) {
        for (auto& [index, query] : *queries) {
            const auto& callable = symbols.callables[symbols.functionCallables[index]];
            auto declaration = symbols.declaration(callable);
            const auto& source = sources[declaration.file];
            if (declaration.incompleteBody) throw at(source, declaration.name.span, "LYM0004", "类型宏的目标函数体尚未完整解析");
            declaration.result = symbols.resultAnnotation(callable, source, declaration.name.span);
            auto body = symbols.prepare(std::move(declaration), callable.variables);
            query.result = typeName(checked, body.result, true);
            std::vector<bool> observed(body.expressions.size());
            auto checker = Checker{body, source, checked, symbols, {}, callable.variables};
            checker.observedExpressions = &observed;
            checker.run();
            query.expressions.resize(observed.size());
            for (ExprId id = 0; id < observed.size(); ++id) if (observed[id]) {
                const auto& info = body.expressions[id];
                query.expressions[id] = typeName(checked, info.sourceType.value_or(info.type), true);
            }
            for (const auto& local : body.locals) if (local.declaration) query.names.emplace(*local.declaration, typeName(checked, local.type, true));
        }
        return checked;
    }
    if (editor && editor->probe) {
        const auto& probe = *editor->probe;
        for (const auto& callable : symbols.callables) {
            const auto& syntax = symbols.declaration(callable);
            const auto& source = sources[syntax.file];
            if (source.path != probe.path || syntax.expressions.empty()) continue;
            auto span = syntax.expressions[syntax.body].span;
            if (source.text.find(probe.marker, span.begin) >= span.end) continue;
            auto declaration = syntax;
            declaration.result = symbols.resultAnnotation(callable, source, syntax.name.span);
            auto body = symbols.prepare(std::move(declaration), callable.variables);
            auto checker = Checker{body, source, checked, symbols, {}, callable.variables};
            checker.editor = editor;
            checker.probing = true;
            checker.run();
        }
        return checked;
    }
    const auto declaredFunctions = checked.functions.size();
    using FunctionSite = std::pair<std::size_t, std::size_t>;
    std::map<FunctionSite, std::vector<FunctionSite>> dependencies;
    std::set<std::size_t> failedInferences;
    auto rememberCalls = [&](SourceAnchor name, std::span<const SourceAnchor> targets) {
        auto& calls = dependencies[{name.file, name.span.begin}];
        for (const auto& call : targets) calls.emplace_back(call.file, call.span.begin);
    };
    auto analyzeBody = [&](auto&& analyze, bool* retainsEffects = nullptr) -> bool {
        checkAnalysisCancellation();
        if (!diagnostics) { analyze(); return true; }
        if (diagnostics->full()) return false;
        Symbols::BodyTrial transaction{symbols};
        if (retainsEffects) symbols.editorBodyEffect = false;
        try {
            analyze();
            if (retainsEffects) *retainsEffects = transaction.retainsEffects();
            transaction.types.committed = true;
            return true;
        } catch (Diagnostic& error) {
            noteMissingConfiguration(error, sources, module);
            diagnostics->add(error);
        }
        catch (const BlockedAnalysis&) {}
        return false;
    };
    if (!macro) for (const auto& callable : symbols.callables) {
        const auto& syntax = symbols.declaration(callable);
        if (!syntax.result.text.empty() || syntax.pendingExpansion) continue;
        if (!analyzeBody([&] {
            const auto& annotation = symbols.resultAnnotation(callable, sources[syntax.file], syntax.name.span);
            if (!callable.generic) checked.functions[callable.target].result = symbols.resolve(syntax, annotation, {});
        })) {
            callable.failedInference = true;
            if (!callable.generic) failedInferences.insert(callable.target);
        }
    }
    if (editor) for (const auto& callable : symbols.callables) {
        const auto& syntax = symbols.declaration(callable);
        if (!callable.generic) symbols.indexSignature(checked.functions[callable.target]);
        const auto& source = sources[syntax.file];
        auto name = editorSpelling(source, syntax.name);
        auto separator = syntax.name.text.rfind("::");
        if ((!syntax.operation && syntax.name.text.find('$', separator == std::string::npos ? 0 : separator + 2) != std::string::npos) ||
            syntax.conversion || syntax.initializer || name == "_") continue;
        if (syntax.constant == ConstKind::Value) {
            editor->descriptions.push_back({{syntax.file, syntax.name.span}, "const " + name + ": " + editorSpelling(source, syntax.result),
                documentationText(source, syntax.name.documentation)});
        } else {
            auto inferred = callable.inferredResult && !callable.failedInference
                ? typeName(checked, symbols.resolve(syntax, *callable.inferredResult, callable.variables)) : std::string{};
            auto signature = symbols.editorSignature(syntax, name, {}, inferred);
            editor->descriptions.push_back({{syntax.file, syntax.name.span}, std::move(signature.label), std::move(signature.documentation)});
        }
    }
    std::set<std::size_t> checkedGenerics;
    std::set<FunctionSite> failedGenerics;
    auto checkGeneric = [&](std::size_t declaration) {
        auto& callable = symbols.callables[declaration];
        if (!callable.generic || (macro && callable.generic->pendingExpansion) || !checkedGenerics.insert(declaration).second) return;
        auto rememberContracts = [&](const CheckedFunction& fn) {
            for (ExprId id = 0; id < fn.expressions.size(); ++id) {
                if (const auto& bound = fn.expressions[id].boundTrait) {
                    if (fn.operatorCalls.contains(id)) {
                        callable.generic->operatorBounds.insert_or_assign(id, std::pair{*bound, fn.expressions[id].alternateTraits});
                    } else if (id < callable.generic->expressions.size()) {
                        auto& call = std::get<Call>(callable.generic->expressions[id].node);
                        call.boundTrait = bound;
                        call.alternateTraits = fn.expressions[id].alternateTraits;
                        if (const auto& owner = std::get<Call>(fn.syntax.expressions[id].node).typeOwner) {
                            call.typeOwner = owner;
                            call.receiver.reset();
                        }
                    }
                }
            }
        };
        for (std::size_t slot = 0; slot < callable.generic->parameters.size(); ++slot) if (callable.generic->parameters[slot].defaultValue) {
            auto helper = symbols.prepare(defaultFunction(*callable.generic, slot), callable.variables);
            auto checker = Checker{helper, sources[helper.syntax.file], checked, symbols, {}, callable.variables};
            checker.editor = editor;
            checker.run();
            rememberContracts(helper);
            rememberCalls(functionAnchor(helper.syntax), helper.calls);
        }
        auto syntax = *callable.generic;
        syntax.result = symbols.resultAnnotation(callable, sources[syntax.file], syntax.name.span);
        auto body = symbols.prepare(std::move(syntax), callable.variables);
        exposeFunction(body, callable.variables);
        symbols.indexSignature(body);
        auto checker = Checker{body, sources[body.syntax.file], checked, symbols, {}, callable.variables};
        checker.editor = editor;
        checker.run();
        if (callable.generic->result.text.empty()) checker.indexType(body.syntax.result.span, body.syntax.name.text, body.result);
        rememberContracts(body);
        rememberCalls(functionAnchor(body.syntax), body.calls);
    };
    if (macro) symbols.checkGeneric = checkGeneric;
    else for (std::size_t index = 0; index < symbols.callables.size(); ++index) {
        const auto& callable = symbols.callables[index];
        if (!callable.generic) continue;
        const auto& syntax = *callable.generic;
        if (syntax.incompleteBody || !analyzeBody([&] { checkGeneric(index); }))
            failedGenerics.emplace(syntax.file, syntax.name.span.begin);
    }
    auto checkBody = [&](std::size_t index) {
        auto& fn = checked.functions[index];
        if (macro && fn.syntax.result.text.empty() && !fn.syntax.pendingExpansion) {
            const auto& callable = *std::ranges::find_if(symbols.callables, [&](const auto& item) { return !item.generic && item.target == index; });
            const auto& result = symbols.resultAnnotation(callable, sources[fn.syntax.file], fn.syntax.name.span);
            fn.result = symbols.resolve(fn.syntax, result, {});
        }
        auto visit = [&](CheckedFunction& body, EditorIndex* indexer) {
            auto checker = Checker{body, sources[body.syntax.file], checked, symbols, {}};
            checker.functionIndex = index;
            if (index < declaredFunctions) checker.editor = indexer;
            checker.run();
            if (body.syntax.result.text.empty()) checker.indexType(body.syntax.result.span, body.syntax.name.text, body.result);
            rememberCalls(functionAnchor(body.syntax), body.calls);
        };
        if (!diagnostics) { visit(fn, editor); return; }
        checkAnalysisCancellation();
        if (diagnostics->full()) return;
        if (fn.syntax.incompleteBody || failedInferences.contains(index) || failedGenerics.contains({fn.syntax.file, fn.syntax.name.span.begin})) return;
        const auto track = bodies && bodies->tracksResults() && index < declaredFunctions && tracksBody(fn.syntax);
        const auto anchor = functionAnchor(fn.syntax);
        if (track) if (auto cached = bodies->find(anchor)) {
            rememberCalls(anchor, cached->calls);
            if (editor) appendEditorBody(*editor, cached->editor);
            bodies->remember(anchor, std::move(*cached));
            fn.expressions.clear();
            ++bodies->stats.reused;
            return;
        }
        EditorBodyCache::Body result;
        bool retainsEffects = false;
        const auto success = analyzeBody([&] {
            auto body = fn;
            if (bodies && !body.syntax.expressions.empty()) ++bodies->stats.checked;
            visit(body, track && editor ? &result.editor : editor);
            fn = std::move(body);
        }, track ? &retainsEffects : nullptr);
        if (track) {
            if (editor) appendEditorBody(*editor, result.editor);
            if (success && !retainsEffects) {
                result.calls = fn.calls;
                bodies->remember(anchor, std::move(result));
            }
        }
    };
    if (macro) {
        auto entry = symbols.callables[symbols.functionCallables[macro->declaration]].target;
        evaluateMacro(checked, sources, *macro, entry, checkBody);
    } else {
        std::map<DynamicMethodKey, std::size_t> slots;
        std::map<Type, std::vector<std::size_t>> methodSlots, casts;
        std::vector<std::pair<std::size_t, std::size_t>> pending;
        auto demand = [&](DynamicMethodKey key, const Source& source, Span site) {
            auto [index, inserted] = slots.try_emplace(key, checked.dynamicMethods.size());
            if (inserted) {
                if (slots.size() > 4096) throw at(source, site, "LYG0004", "动态接口的方法实例超过 4096 个");
                const auto& trait = symbols.interfaceTrait(key.owner);
                const auto& method = trait.methods[key.method];
                auto shape = symbols.requiredShape(key.owner, trait, method, source, site, key.arguments);
                auto& ownerSlots = methodSlots[key.owner];
                checked.dynamicMethods.push_back({std::move(key), ownerSlots.size(), std::move(shape.parameters), shape.result, shape.asynchronous});
                ownerSlots.push_back(index->second);
                for (auto cast : casts[checked.dynamicMethods.back().key.owner]) pending.emplace_back(cast, index->second);
            }
            return index->second;
        };
        std::size_t nextFunction = 0, nextCast = 0, nextSlot = 0;
        while (nextFunction < checked.functions.size() || nextSlot < pending.size()) {
            if (nextFunction < checked.functions.size()) {
                const auto index = nextFunction++;
                checkBody(index);
                if (diagnostics && !diagnostics->errors.empty()) continue;
                auto& body = checked.functions[index];
                for (ExprId id = 0; id < body.expressions.size(); ++id) if (const auto& key = body.expressions[id].dynamicMethod) {
                    auto target = demand(*key, sources[body.syntax.file], body.syntax.expressions[id].span);
                    body.expressions[id].target = checked.dynamicMethods[target].slot;
                }
                for (; nextCast < checked.dynamicCasts.size(); ++nextCast) {
                    auto type = checked.dynamicCasts[nextCast].to;
                    casts[type].push_back(nextCast);
                    for (auto method : methodSlots[type]) pending.emplace_back(nextCast, method);
                }
                continue;
            }
            if (diagnostics && !diagnostics->errors.empty()) break;
            auto [castIndex, methodIndex] = pending[nextSlot++];
            auto& cast = checked.dynamicCasts[castIndex];
            auto key = checked.dynamicMethods[methodIndex].key;
            const auto& function = checked.functions[cast.function].syntax;
            const auto& source = sources[function.file];
            const auto& trait = symbols.interfaceTrait(cast.to);
            const auto& method = trait.methods[key.method];
            if (cast.from.kind == Type::Dyn) {
                if (const auto* implementation = symbols.interfaceMethod(cast.from, trait, method, source, cast.site)) {
                    const auto& methods = symbols.interfaceTrait(cast.from).methods;
                    auto sourceMethod = demand({cast.from, static_cast<std::size_t>(implementation - methods.data()), key.arguments}, source, cast.site);
                    cast.entries.emplace(methodIndex, DynamicEntry{DynamicEntry::Source, sourceMethod});
                    continue;
                }
            }
            auto implementation = symbols.traitTarget(cast.from, trait, method, key.arguments, source, function.file, cast.site);
            if (!implementation && method.defaultFunction)
                implementation = symbols.traitDefault(cast.from, method, key.arguments, source, cast.site);
            if (!implementation) throw at(source, cast.site, "LYG0005", "缺少可分派的动态接口实现：" + method.name.text);
            cast.entries.emplace(methodIndex, DynamicEntry{DynamicEntry::Concrete, *implementation});
        }
    }
    if (diagnostics) {
        diagnostics->warnings = checked.warnings;
        if (!diagnostics->errors.empty()) return checked;
    }
    for (const auto& callable : symbols.callables) if (callable.inferredResult) {
        const auto& syntax = symbols.declaration(callable);
        FunctionSite root{syntax.file, syntax.name.span.begin};
        std::set<FunctionSite> visited{root};
        auto rootCalls = dependencies.find(root);
        if (rootCalls == dependencies.end()) continue;
        auto work = rootCalls->second;
        for (std::size_t index = 0; index < work.size(); ++index) {
            auto target = work[index];
            if (target == root) throw at(sources[syntax.file], syntax.name.span, "LYT0020", "递归函数需要标注返回类型");
            if (visited.insert(target).second) if (auto next = dependencies.find(target); next != dependencies.end())
                work.insert(work.end(), next->second.begin(), next->second.end());
        }
    }
    enum class Mark { Unseen, Visiting, Done };
    std::vector<Mark> marks(checked.aggregates.size());
    auto layout = [&](auto&& visit, std::size_t id) -> void {
        if (marks[id] == Mark::Done) return;
        marks[id] = Mark::Visiting;
        const auto& record = checked.aggregates[id];
        for (std::size_t slot = 0; slot < record.fields.size(); ++slot) {
            auto descend = [&](auto&& self, Type field) -> void {
                if (field.kind == Type::Option || field.kind == Type::Result) {
                    self(self, checked.sumTypes[field.shape].success);
                    if (field.kind == Type::Result) self(self, checked.sumTypes[field.shape].failure);
                } else if (field.kind == Type::Record && !checked.aggregates[field.shape].syntax.reference) {
                    if (marks[field.id] == Mark::Visiting) throw at(sources[record.syntax.file], record.syntax.fields[slot].type.span, "LYT0007", "值字段形成无限大小的内联布局：" + record.syntax.name.text + " → " + typeName(checked, field));
                    visit(visit, field.id);
                }
            };
            descend(descend, record.fields[slot]);
        }
        marks[id] = Mark::Done;
    };
    for (std::size_t id = 0; id < checked.aggregates.size(); ++id) layout(layout, id);
    validateForeignDeclarations(checked, sources);
    if (requireEntry && !checked.entry) throw Diagnostic{"LYN0001", "可执行包缺少入口 fn main()"};
    if (!macro && bodies && bodies->tracksResults()) evaluateConstants(checked, sources, [&](auto index) {
        bodies->requireBody(functionAnchor(checked.functions[index].syntax));
    });
    else if (!macro) evaluateConstants(checked, sources);
    for (const auto& deferred : checked.deferredPatternChecks) {
        std::vector<const CheckedPattern*> patterns;
        for (const auto& pattern : deferred.patterns) patterns.push_back(&pattern);
        if (auto missing = missingPattern(checked, deferred.subject, patterns, deferred.use))
            throw uncoveredPattern(sources[deferred.file], deferred.site, deferred.use, *missing);
    }
    for (const auto& match : checked.matchCoverage) if (!macro) for (auto site : redundantPatterns(checked, match))
        checked.warnings.push_back(at(sources[match.file], site, "LYW0002", "此模式已被前面的无守卫模式覆盖，或无法匹配任何值"));
    if (reference) for (const auto& callable : symbols.callables) {
        const auto& fn = symbols.declaration(callable);
        if (!fn.isPublic) continue;
        const auto& source = sources[fn.file];
        auto key = overloadKey(fn, [&](const Identifier& type) { return symbols.expandAliases(type, source); });
        std::vector<std::string> shape{std::to_string(key.typeParameters)};
        for (auto slot = static_cast<std::size_t>(fn.hasReceiver); slot < key.parameters.size(); ++slot) {
            const auto& [type, variadic, passing] = key.parameters[slot];
            shape.push_back(std::string(passingName(passing)) + ':' + type + (variadic ? "..." : ""));
        }
        if (fn.conversion) shape.push_back("->" + mapTypeNames(symbols.expandAliases(fn.result, source), [](const auto& name) { return name; }));
        reference->emplace(functionAnchor(fn), std::move(shape));
    }
    auto warningKey = [](const Diagnostic& diagnostic) {
        return std::tuple(std::string_view(diagnostic.site->file), diagnostic.site->start.offset, diagnostic.site->end.offset, std::string_view(diagnostic.code));
    };
    std::ranges::stable_sort(checked.warnings, {}, warningKey);
    auto duplicates = std::ranges::unique(checked.warnings, {}, warningKey);
    checked.warnings.erase(duplicates.begin(), duplicates.end());
    checked.matchCoverage.clear();
    if (diagnostics) diagnostics->warnings = std::move(checked.warnings);
    return checked;
} catch (Diagnostic& error) {
    noteMissingConfiguration(error, sources, module);
    throw;
}

CheckedModule check(Module module, const std::vector<Source>& sources, bool requireEntry, MacroExecution* macro, EditorIndex* editor) {
    return checkProgram(std::move(module), sources, requireEntry, macro, editor, nullptr);
}

CheckedModule checkReference(const Module& module, const std::vector<Source>& sources, ReferenceOverloads& overloads) {
    return checkProgram(module, sources, false, nullptr, nullptr, nullptr, nullptr, nullptr, &overloads);
}

std::vector<BuiltinReference> builtinReference() {
    CheckedModule checked;
    const std::vector<Source> sources{sourceText("<builtin>", {}, {})};
    Symbols symbols{checked, sources, {}, {}, {}, {}, {}, {}, {}, {}};
    std::vector<BuiltinReference> entries;
    builtinEnumerations([&](Enumeration item, std::string_view docs, const auto& cases) {
        BuiltinReference declaration{item.name.text, "enum", {}, {}, {}, {}, {}, std::string(docs)};
        for (const auto& parameter : item.typeParameters) declaration.typeParameters.push_back(parameter.text);
        entries.push_back(std::move(declaration));
        auto result = nominalAnnotation(item).text;
        for (const auto& [variant, documentation] : cases) {
            BuiltinReference entry{variant.name.text, "case", item.name.text, result, {}, {}, {}, std::string(documentation)};
            for (const auto& field : variant.fields) entry.parameters.push_back({field.name ? field.name->text : "", field.type.text});
            entries.push_back(std::move(entry));
        }
        symbols.enums.emplace(item.name.text, symbols.enumDeclarations.size());
        symbols.enumDeclarations.push_back(std::move(item));
    });
    symbols.variants.resize(symbols.enumDeclarations.size());
    Type element{Type::Variable, 0}, failure{Type::Variable, 1};
    checked.variableNames = {"T", "E"};
    auto addType = [&](const std::string& name, Type type, std::string_view documentation, std::vector<std::string> parameters = {}) {
        auto kind = type.kind == Type::Exception ? "exception" : "type";
        entries.push_back({name, kind, {}, {}, {}, std::move(parameters), {}, std::string(documentation)});
        symbols.builtinMembers(type, {}, [&](auto method, const Symbols::BuiltinMember& info) {
            BuiltinReference item{std::string(method), "method", name, typeName(checked, info.shape.result)};
            for (std::size_t slot = 0; slot < info.shape.parameters.size(); ++slot)
                item.parameters.push_back({info.shape.labels[slot], typeName(checked, info.shape.parameters[slot])});
            if (info.context == Symbols::MemberContext::AsyncBody) item.context = "async";
            if (info.context == Symbols::MemberContext::Unsafe) item.context = "unsafe";
            item.documentation = info.documentation;
            entries.push_back(std::move(item));
        });
        symbols.builtinProperties(type, {}, [&](auto property, auto value, auto, std::string_view docs) {
            entries.push_back({std::string(property), "property", name, typeName(checked, value), {}, {}, {}, std::string(docs)});
        });
    };
    for (const auto& item : scalarTypes) addType(typeName(checked, item.type), item.type, item.documentation);
    for (const auto& symbol : editorBuiltins(true)) if (auto type = numberType(symbol.label)) {
        auto name = typeName(checked, *type);
        auto width = std::to_string(numberWidth(*type));
        if (name != symbol.label) entries.push_back({symbol.label, "typeAlias", {}, name, {}, {}, {}, "`" + name + "` 的透明别名，使用相同的表示和操作。"});
        else if (type->kind == Type::Real) addType(name, *type, width + " 位 IEEE 754 浮点数，支持正负零、无穷大和 NaN。");
        else if (type->kind == Type::Int) addType(name, *type, width + " 位有符号整数。运算溢出时抛出 `ArithmeticError`。");
        else addType(name, *type, width + " 位无符号整数。运算溢出时抛出 `ArithmeticError`。");
    }
    addType("Range", Type::IntRange, "整数区间，用 `start..end` 包含结束值，或用 `start..<end` 排除结束值。", {"Int"});
    for (const auto& item : builtinGenerics) {
        std::vector<std::string> parameters;
        for (auto name : item.parameters) if (!name.empty()) parameters.emplace_back(name);
        const Type types[] = {element, failure};
        auto type = symbols.instantiateBuiltin(item.kind, std::span(types).first(parameters.size()));
        addType(std::string(item.name), type, item.documentation, std::move(parameters));
    }
    constexpr std::pair<SumTag, std::string_view> sums[] = {
        {SumTag::None, "没有值，不携带载荷。"},
        {SumTag::Some, "携带一个存在的值；如果值也是可选类型，可以表示 `Some(None)`。"},
        {SumTag::Ok, "操作成功，携带结果值。"},
        {SumTag::Err, "操作因业务原因失败，携带 `E` 类型的错误值。"},
    };
    for (auto [tag, docs] : sums) {
        bool optional = optionTag(tag);
        BuiltinReference item{std::string(tagName(tag)), "case", optional ? "Option" : "Result", optional ? "Option<T>" : "Result<T,E>", {}, {}, {}, std::string(docs)};
        if (tag != SumTag::None) item.parameters.push_back({successTag(tag) ? "value" : "error", successTag(tag) ? "T" : "E"});
        entries.push_back(std::move(item));
    }
    constexpr std::string_view exceptionDocs[] = {
        "可抛出的异常类型，也是其他异常的共同类型；业务失败通常用 `Result` 表示。",
        "异步发送无法完成，因为通道已经关闭。",
        "列表、文本或字节的索引或切片超出有效范围。",
        "整数溢出、除零或无效数值运算等算术失败。",
        "任务等待形成循环依赖，无法继续推进。",
        "从 `None` 或 `Err` 强制取值失败；可通过 `failure` 查看附带的业务错误。",
    };
    static_assert(std::size(exceptionDocs) == std::size(builtinExceptionNames));
    for (std::size_t index = 0; index < std::size(builtinExceptionNames); ++index) {
        std::string name(builtinExceptionNames[index]);
        addType(name, Type{Type::Exception, index}, exceptionDocs[index]);
        entries.push_back({name, "constructor", name, name, {{"message", "String"}}, {}, {}, "构造带自定义消息的 `" + name + "`；构造本身不会抛出它。"});
    }
    for (const auto& rule : builtinCalls) {
        bool constructor = rule.callee == Callee::ChannelCreate || rule.callee == Callee::LocalKey || rule.callee == Callee::FreezeList || rule.callee == Callee::BusinessError;
        auto kind = constructor ? "constructor" : rule.owner.empty() ? "function" : "staticMethod";
        BuiltinReference entry{std::string(rule.name), kind, std::string(constructor ? rule.name : rule.owner), std::string(rule.result),
            {}, {}, std::string(rule.context), std::string(rule.documentation)};
        for (auto [name, type] : rule.parameters) if (!name.empty()) entry.parameters.push_back({std::string(name), std::string(type)});
        auto generics = rule.generics;
        while (!generics.empty()) {
            auto next = generics.find(',');
            entry.typeParameters.emplace_back(generics.substr(0, next));
            generics.remove_prefix(next == generics.npos ? generics.size() : next + 1);
        }
        if (rule.callee == Callee::BusinessError) entry.parameters.back().defaultValue = "None";
        if (rule.callee == Callee::CallbackRegister) {
            auto unit = entry;
            unit.parameters.resize(1);
            unit.parameters.front().type = "(Args...) -> Unit";
            unit.typeParameters.clear();
            unit.documentation = "登记无返回值的同步 C 回调，无须提供回退值；回调失败时用 `takeError()` 取出 Lyra 异常。";
            entries.push_back(std::move(unit));
        }
        entries.push_back(std::move(entry));
    }
    entries.push_back({"Eq", "trait", {}, {}, {}, {}, {}, "用于泛型约束，要求类型支持相等比较；值类型可由其字段或载荷自动获得该能力。"});
    entries.push_back({"Hash", "trait", {}, {}, {}, {}, {}, "用于泛型约束，要求类型可以计算哈希；与 `Eq` 一起用于哈希集合时，相等值必须产生相同哈希。"});
    entries.push_back({"equals", "method", "Eq", "Bool", {{"other", "Self"}}, {}, {}, "判断两个同类型值是否相等。自定义实现应满足自反、对称和传递。"});
    entries.push_back({"hashCode", "method", "Hash", "Int", {}, {}, {}, "返回用于哈希容器的整数；哈希相同不代表值相等，不应当作跨版本的持久化标识。"});
    entries.push_back({"Ord", "trait", {}, {}, {}, {}, {}, "泛型全序约束，包含 Eq。字段或载荷均可全序比较的值类型自动满足该约束。"});
    entries.push_back({"compareTo", "method", "Ord", "Int", {{"other", "Self"}}, {}, {}, "按全序比较同类型值，返回负数、零或正数。比较结果为零时两值须相等。"});
    return entries;
}

void checkMacroTypes(Module module, const std::vector<Source>& sources, std::map<std::size_t, MacroTypeQuery>& queries) {
    checkProgram(std::move(module), sources, false, nullptr, nullptr, nullptr, &queries);
}

void checkForDiagnostics(Module module, const std::vector<Source>& sources, bool requireEntry, AnalysisDiagnostics& diagnostics, EditorIndex* editor) {
    try { checkProgram(std::move(module), sources, requireEntry, nullptr, editor, &diagnostics); }
    catch (const Diagnostic& error) { diagnostics.add(error); }
    catch (const BlockedAnalysis&) {}
}

std::vector<std::vector<FunctionBodyRange>> checkBodyRanges(const Module& module, std::span<const Source> sources) {
    std::vector<std::vector<FunctionBodyRange>> result(sources.size());
    for (const auto& fn : module.functions) {
        const auto& source = sources[fn.file];
        if (source.previous || source.origin || !tracksBody(fn)) continue;
        const auto span = fn.expressions[fn.body].span;
        auto text = std::string_view(source.text).substr(span.begin, span.end - span.begin);
        if (span.begin >= fn.name.span.end && text.starts_with('{') && text.ends_with('}'))
            result[fn.file].push_back({functionAnchor(fn), span});
    }
    for (auto& ranges : result) {
        std::ranges::sort(ranges, {}, &FunctionBodyRange::body);
        if (std::ranges::adjacent_find(ranges, [](const auto& left, const auto& right) { return left.body.end > right.body.begin; }) != ranges.end())
            ranges.clear();
    }
    return result;
}

BodyCheckStats checkIncrementally(Module module, const std::vector<Source>& sources, bool requireEntry, AnalysisDiagnostics& diagnostics,
    const CheckedBodyCalls* previous, CheckedBodyCalls* checked) {
    BodyCheckSession bodies{previous, checked};
    try { checkProgram(std::move(module), sources, requireEntry, nullptr, nullptr, &diagnostics, nullptr, &bodies); }
    catch (const Diagnostic& error) { diagnostics.add(error); }
    catch (const BlockedAnalysis&) {}
    return bodies.stats;
}

EditorBodyAnalysis checkForEditor(Module module, const std::vector<Source>& sources, bool requireEntry, AnalysisDiagnostics& diagnostics,
    EditorIndex& editor, const EditorBodyBaseline& previous) {
    if (!diagnostics.errors.empty()) {
        checkForDiagnostics(std::move(module), sources, requireEntry, diagnostics, &editor);
        return {};
    }
    BodyCheckSession bodies{module, sources, previous};
    try { checkProgram(std::move(module), sources, requireEntry, nullptr, &editor, &diagnostics, nullptr, &bodies); }
    catch (const Diagnostic& error) { diagnostics.add(error); }
    catch (const BlockedAnalysis&) {}
    return {std::move(bodies.cache), bodies.stats.checked, bodies.stats.reused};
}

}
