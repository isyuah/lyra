module;
#include <cstddef>
#include <cstdint>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module lyra.collections;
import lyra.gc_layout;
import lyra.source;

namespace lyra {
namespace {

constexpr auto listReceiver = "lyra.list.receiver";
constexpr auto freshList = "lyra.list.fresh";
constexpr auto exclusiveList = "lyra.list.exclusive";

}
}

export namespace lyra {

enum class ArgumentMode { Fixed, Item, Spread };
struct ParameterShape { std::string_view name; bool defaulted, variadic; };
struct ArgumentShape { std::optional<std::string_view> label; bool spread; Span site; bool trailing{}; };
struct ArgumentSlot { std::size_t index; ArgumentMode mode; };
struct CallPlan {
    std::vector<ArgumentSlot> explicitSlots;
    std::vector<std::size_t> defaults;
    std::optional<std::size_t> variadic;
};

CallPlan bindArguments(std::span<const ParameterShape> parameters, std::span<const ArgumentShape> arguments,
                       const Source& source, Span call, std::string_view name, bool partial = false) {
    CallPlan plan;
    if (!parameters.empty() && parameters.back().variadic) plan.variadic = parameters.size() - 1;
    auto fixed = plan.variadic.value_or(parameters.size());
    std::vector<std::optional<Span>> filled(fixed);
    std::size_t position = 0;
    bool named = false;
    for (const auto& arg : arguments) {
        if (arg.label || arg.trailing) {
            named = true;
            std::size_t slot = arg.trailing ? parameters.size() - 1 : 0;
            if (arg.label) {
                while (slot < parameters.size() && parameters[slot].name != *arg.label) ++slot;
                if (slot == parameters.size()) throw at(source, arg.site, "LYT0002", "未知的命名实参：" + std::string(*arg.label));
                if (slot == plan.variadic) throw at(source, arg.site, "LYT0002", "变长形参只接收位置实参：" + std::string(*arg.label));
            }
            if (filled[slot]) {
                auto error = at(source, arg.site, "LYT0002", "重复绑定形参：" + (parameters[slot].name.empty() ? std::string("末尾函数形参") : std::string(parameters[slot].name)));
                auto previous = source.origin ? *source.origin : source.site(*filled[slot]);
                error.hint = "先前的实参位于 " + previous.file + ':' + std::to_string(previous.start.line) + ':' + std::to_string(previous.start.column);
                throw error;
            }
            if (arg.spread) throw at(source, arg.site, "LYT0002", "展开只能填入变长形参");
            filled[slot] = arg.site;
            plan.explicitSlots.push_back({slot, ArgumentMode::Fixed});
        } else {
            if (named) throw at(source, arg.site, "LYT0002", "位置实参须在命名实参之前");
            if (arg.spread) {
                if (!plan.variadic) throw at(source, arg.site, "LYT0002", "没有可接收展开元素的变长形参");
                position = fixed;
            }
            if (position < fixed) {
                filled[position] = arg.site;
                plan.explicitSlots.push_back({position++, ArgumentMode::Fixed});
            } else if (plan.variadic) {
                plan.explicitSlots.push_back({*plan.variadic, arg.spread ? ArgumentMode::Spread : ArgumentMode::Item});
            } else throw at(source, arg.site, "LYT0002", std::string(name) + " 的位置实参过多");
        }
    }
    for (std::size_t slot = 0; slot < fixed; ++slot) {
        if (filled[slot]) continue;
        if (partial) continue;
        if (!parameters[slot].defaulted) throw at(source, call, "LYT0002", std::string(name) + " 缺少形参：" + std::string(parameters[slot].name));
        plan.defaults.push_back(slot);
    }
    return plan;
}

// Follow each fresh list and every possible alias before async frames and GC spills are emitted.
void markExclusiveListAccesses(llvm::Function& function) {
    llvm::DenseSet<llvm::CallInst*> allocations;
    for (auto& instruction : llvm::instructions(function)) {
        auto* allocation = llvm::dyn_cast<llvm::CallInst>(&instruction);
        if (!allocation || !allocation->hasFnAttr(freshList) || allocations.contains(allocation)) continue;

        llvm::SmallVector<llvm::Value*, 16> pending{allocation};
        llvm::DenseSet<llvm::Value*> visited;
        llvm::SmallVector<std::pair<llvm::CallBase*, unsigned>, 16> accesses;
        bool escaped = false;
        while (!pending.empty()) {
            auto* value = pending.pop_back_val();
            if (!visited.insert(value).second) continue;
            if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(value)) {
                if (!llvm::isAllocaPromotable(slot)) { escaped = true; continue; }
                for (auto* user : slot->users()) {
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) pending.push_back(store->getValueOperand());
                    else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user)) pending.push_back(load);
                }
                continue;
            }
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value)) {
                if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand())) pending.push_back(slot);
                else { escaped = true; continue; }
            } else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value)) {
                pending.append(phi->incoming_values().begin(), phi->incoming_values().end());
            } else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value)) {
                pending.push_back(select->getTrueValue());
                pending.push_back(select->getFalseValue());
            } else {
                auto* call = llvm::dyn_cast<llvm::CallInst>(value);
                if (!call || !call->hasFnAttr(freshList)) { escaped = true; continue; }
                allocations.insert(call);
            }
            for (auto& use : value->uses()) {
                auto* user = use.getUser();
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(user); call && call->isArgOperand(&use)) {
                    auto index = call->getArgOperandNo(&use);
                    if (call->getAttributes().hasParamAttr(index, listReceiver)) {
                        accesses.emplace_back(call, index);
                        continue;
                    }
                }
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store && use.getOperandNo() == 0) {
                    if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand())) {
                        pending.push_back(slot);
                        continue;
                    }
                } else if (llvm::isa<llvm::PHINode, llvm::SelectInst>(user)) {
                    pending.push_back(user);
                    continue;
                } else if (llvm::isa<llvm::ICmpInst, llvm::DbgInfoIntrinsic>(user)) continue;
                escaped = true;
            }
        }
        if (!escaped) for (auto [call, index] : accesses)
            call->addParamAttr(index, llvm::Attribute::get(function.getContext(), exclusiveList));
    }
}

void specializeListAccesses(llvm::Module& module, bool singleThreaded) {
    for (auto& function : module) for (auto& instruction : llvm::instructions(function)) {
        auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
        if (!call) continue;
        if (call->hasFnAttr(freshList)) call->removeFnAttr(freshList);
        auto attrs = call->getAttributes();
        if (!attrs.hasParamAttr(0, listReceiver)) continue;
        bool exclusive = true;
        for (unsigned index = 0; index < call->arg_size() && attrs.hasParamAttr(index, listReceiver); ++index) {
            exclusive &= attrs.hasParamAttr(index, exclusiveList);
            attrs = attrs.removeParamAttribute(module.getContext(), index, listReceiver);
            attrs = attrs.removeParamAttribute(module.getContext(), index, exclusiveList);
        }
        call->setAttributes(attrs);
        if (singleThreaded || exclusive) {
            auto name = call->getCalledFunction()->getName();
            auto local = name == "lyraListSize" ? "lyraFrozenListSize" : (name + "Local").str();
            call->setCalledFunction(module.getOrInsertFunction(local, call->getFunctionType()));
        }
    }
}

struct NativeLists {
    llvm::IRBuilder<>& builder;
    NativeGcValues& roots;

    llvm::Value* create(llvm::Constant* layout, std::size_t capacity = 0) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        auto call = module().getOrInsertFunction("lyraListCreate", pointer, pointer, builder.getInt64Ty());
        return fresh(builder.CreateCall(call, {layout, builder.getInt64(capacity)}));
    }

    llvm::Value* size(llvm::Value* list, bool frozen = false) const {
        auto* call = builder.CreateCall(module().getOrInsertFunction(frozen ? "lyraFrozenListSize" : "lyraListSize",
            builder.getInt64Ty(), builder.getPtrTy()), {list});
        return frozen ? call : access(call);
    }

    llvm::Value* slice(llvm::Value* list, llvm::Value* start) const {
        gcSafePoint(builder);
        auto slice = module().getOrInsertFunction("lyraListSlice", builder.getPtrTy(), builder.getPtrTy(), builder.getInt64Ty());
        return fresh(access(builder.CreateCall(slice, {list, start})));
    }

    llvm::Value* sliceRange(bool bytes, llvm::Value* collection, llvm::Value* range, llvm::Value* errorType, llvm::Value* errorSlot) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        auto integer = builder.getInt64Ty();
        auto flag = builder.getInt8Ty();
        auto slice = module().getOrInsertFunction(bytes ? "lyraBytesSlice" : "lyraListSliceRange", pointer, pointer, integer, integer, flag, pointer, pointer);
        auto* call = builder.CreateCall(slice, {collection, builder.CreateExtractValue(range, 0), builder.CreateExtractValue(range, 1),
            builder.CreateZExt(builder.CreateExtractValue(range, 2), flag), errorType, errorSlot});
        return bytes ? reference(call) : fresh(access(call));
    }

    void add(llvm::Value* list, llvm::Value* value, const GcShape& shape) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        auto call = module().getOrInsertFunction("lyraListAdd", builder.getVoidTy(), pointer, pointer);
        access(builder.CreateCall(call, {list, input(value, shape)}))->addParamAttr(1, llvm::Attribute::NoCapture);
    }

    void clear(llvm::Value* list) const {
        auto call = module().getOrInsertFunction("lyraListClear", builder.getVoidTy(), builder.getPtrTy());
        access(builder.CreateCall(call, {list}));
    }

    void extend(llvm::Value* list, llvm::Value* values) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        auto extend = module().getOrInsertFunction("lyraListExtend", builder.getVoidTy(), pointer, pointer);
        access(builder.CreateCall(extend, {list, values}), 2);
    }

    void extendAny(llvm::Value* list, llvm::Value* values, llvm::Value* type) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        auto extend = module().getOrInsertFunction("lyraListExtendAny", builder.getVoidTy(), pointer, pointer, pointer);
        access(builder.CreateCall(extend, {list, values, type}), 2);
    }

    void checkIndex(llvm::Value* list, llvm::Value* index, llvm::Value* errorType, llvm::Value* errorSlot) const {
        auto pointer = builder.getPtrTy();
        auto call = module().getOrInsertFunction("lyraListCheckIndex", builder.getVoidTy(), pointer, builder.getInt64Ty(), pointer, pointer);
        access(builder.CreateCall(call, {list, index, errorType, errorSlot}));
    }

    llvm::AllocaInst* get(llvm::Value* list, llvm::Value* index, llvm::Type* type, const GcShape& shape,
                         llvm::Value* errorType, llvm::Value* errorSlot) const {
        return read("lyraListGet", list, index, type, shape, errorType, errorSlot);
    }

    llvm::Value* frozenGet(llvm::Value* list, llvm::Value* index, llvm::Value* errorType, llvm::Value* errorSlot) const {
        auto* pointer = builder.getPtrTy();
        auto access = module().getOrInsertFunction("lyraFrozenListGet", pointer, pointer, builder.getInt64Ty(), pointer, pointer);
        return reference(builder.CreateCall(access, {list, index, errorType, errorSlot}));
    }

    std::pair<llvm::Value*, llvm::AllocaInst*> getOrNone(llvm::Value* list, llvm::Value* index, llvm::Type* type, const GcShape& shape) const {
        auto* slot = scratch(type, shape);
        auto* pointer = builder.getPtrTy();
        auto* flag = builder.getInt8Ty();
        auto* call = index
            ? builder.CreateCall(module().getOrInsertFunction("lyraListGetOrNone", flag, pointer, builder.getInt64Ty(), pointer), {list, index, slot})
            : builder.CreateCall(module().getOrInsertFunction("lyraListLastOrNone", flag, pointer, pointer), {list, slot});
        output(*access(call), index ? 2 : 1);
        return {builder.CreateIsNotNull(call), slot};
    }

    llvm::Value* frozenData(llvm::Value* list) const {
        auto pointer = builder.getPtrTy();
        return reference(builder.CreateCall(module().getOrInsertFunction("lyraFrozenListData", pointer, pointer), {list}));
    }

    llvm::Value* item(llvm::Value* data, llvm::Value* index, llvm::Type* type) const {
        if (!module().getDataLayout().getTypeAllocSize(type).getFixedValue()) return llvm::Constant::getNullValue(type);
        return builder.CreateLoad(type, builder.CreateInBoundsGEP(type, data, index));
    }

    void set(llvm::Value* list, llvm::Value* index, std::uint64_t offset, llvm::Value* value, const GcShape& shape,
             llvm::Value* errorType, llvm::Value* errorSlot) const {
        auto pointer = builder.getPtrTy();
        auto integer = builder.getInt64Ty();
        auto bytes = module().getDataLayout().getTypeStoreSize(value->getType()).getFixedValue();
        auto call = module().getOrInsertFunction("lyraListSet", builder.getVoidTy(), pointer, integer, integer, integer, pointer, pointer, pointer);
        access(builder.CreateCall(call, {list, index, builder.getInt64(offset), builder.getInt64(bytes), input(value, shape), errorType, errorSlot}))
            ->addParamAttr(4, llvm::Attribute::NoCapture);
    }

    llvm::AllocaInst* removeAt(llvm::Value* list, llvm::Value* index, llvm::Type* type, const GcShape& shape,
                              llvm::Value* errorType, llvm::Value* errorSlot) const {
        return read("lyraListRemoveAt", list, index, type, shape, errorType, errorSlot);
    }

private:
    llvm::Module& module() const { return *builder.GetInsertBlock()->getModule(); }

    llvm::CallInst* access(llvm::CallInst* call, unsigned receivers = 1) const {
        auto attr = llvm::Attribute::get(builder.getContext(), listReceiver);
        for (unsigned index = 0; index < receivers; ++index) call->addParamAttr(index, attr);
        return call;
    }

    llvm::Value* fresh(llvm::CallInst* call) const {
        call->addFnAttr(llvm::Attribute::get(builder.getContext(), freshList));
        return reference(call);
    }

    llvm::Value* reference(llvm::Value* value) const {
        roots.rememberReference(value);
        return value;
    }

    llvm::AllocaInst* scratch(llvm::Type* type, const GcShape& shape) const {
        auto& entry = builder.GetInsertBlock()->getParent()->getEntryBlock();
        auto* slot = llvm::IRBuilder<>(&entry, entry.getFirstInsertionPt()).CreateAlloca(type, nullptr, "list.value");
        roots.scratch(slot, shape);
        return slot;
    }

    llvm::Value* input(llvm::Value* value, const GcShape& shape) const {
        auto* slot = scratch(value->getType(), shape);
        builder.CreateStore(value, slot);
        return slot;
    }

    static void output(llvm::CallInst& call, unsigned index) {
        call.addParamAttr(index, llvm::Attribute::NoCapture);
        call.addParamAttr(index, llvm::Attribute::get(call.getContext(), "lyra.gc.output"));
    }

    llvm::AllocaInst* read(llvm::StringRef name, llvm::Value* list, llvm::Value* index, llvm::Type* type, const GcShape& shape,
                           llvm::Value* errorType, llvm::Value* errorSlot) const {
        auto pointer = builder.getPtrTy();
        auto* slot = scratch(type, shape);
        auto call = module().getOrInsertFunction(name, builder.getVoidTy(), pointer, builder.getInt64Ty(), pointer, pointer, pointer);
        output(*access(builder.CreateCall(call, {list, index, slot, errorType, errorSlot})), 2);
        return slot;
    }
};

}
