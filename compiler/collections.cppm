module;
#include <cstddef>
#include <cstdint>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module lyra.collections;
import lyra.gc_layout;
import lyra.source;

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

struct NativeLists {
    llvm::IRBuilder<>& builder;
    NativeGcValues& roots;

    llvm::Value* create(llvm::Constant* layout, std::size_t capacity = 0) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        auto call = module().getOrInsertFunction("lyraListCreate", pointer, pointer, builder.getInt64Ty());
        return reference(builder.CreateCall(call, {layout, builder.getInt64(capacity)}));
    }

    llvm::Value* size(llvm::Value* list, bool frozen = false) const {
        return builder.CreateCall(module().getOrInsertFunction(frozen ? "lyraFrozenListSize" : "lyraListSize",
            builder.getInt64Ty(), builder.getPtrTy()), {list});
    }

    llvm::Value* slice(llvm::Value* list, llvm::Value* start) const {
        gcSafePoint(builder);
        return reference(builder.CreateCall(module().getOrInsertFunction("lyraListSlice", builder.getPtrTy(), builder.getPtrTy(), builder.getInt64Ty()), {list, start}));
    }

    llvm::Value* sliceRange(const char* symbol, llvm::Value* collection, llvm::Value* range, llvm::Value* errorType, llvm::Value* errorSlot) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        auto integer = builder.getInt64Ty();
        auto flag = builder.getInt8Ty();
        auto slice = module().getOrInsertFunction(symbol, pointer, pointer, integer, integer, flag, pointer, pointer);
        return reference(builder.CreateCall(slice, {collection, builder.CreateExtractValue(range, 0), builder.CreateExtractValue(range, 1),
            builder.CreateZExt(builder.CreateExtractValue(range, 2), flag), errorType, errorSlot}));
    }

    void add(llvm::Value* list, llvm::Value* value, const GcShape& shape) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        auto call = module().getOrInsertFunction("lyraListAdd", builder.getVoidTy(), pointer, pointer);
        builder.CreateCall(call, {list, input(value, shape)})->addParamAttr(1, llvm::Attribute::NoCapture);
    }

    void extend(llvm::Value* list, llvm::Value* values) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        builder.CreateCall(module().getOrInsertFunction("lyraListExtend", builder.getVoidTy(), pointer, pointer), {list, values});
    }

    void extendAny(llvm::Value* list, llvm::Value* values, llvm::Value* type) const {
        gcSafePoint(builder);
        auto pointer = builder.getPtrTy();
        builder.CreateCall(module().getOrInsertFunction("lyraListExtendAny", builder.getVoidTy(), pointer, pointer, pointer), {list, values, type});
    }

    void checkIndex(llvm::Value* list, llvm::Value* index, llvm::Value* errorType, llvm::Value* errorSlot) const {
        auto pointer = builder.getPtrTy();
        auto call = module().getOrInsertFunction("lyraListCheckIndex", builder.getVoidTy(), pointer, builder.getInt64Ty(), pointer, pointer);
        builder.CreateCall(call, {list, index, errorType, errorSlot});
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
        output(*call, index ? 2 : 1);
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
        builder.CreateCall(call, {list, index, builder.getInt64(offset), builder.getInt64(bytes), input(value, shape), errorType, errorSlot})
            ->addParamAttr(4, llvm::Attribute::NoCapture);
    }

    llvm::AllocaInst* removeAt(llvm::Value* list, llvm::Value* index, llvm::Type* type, const GcShape& shape,
                              llvm::Value* errorType, llvm::Value* errorSlot) const {
        return read("lyraListRemoveAt", list, index, type, shape, errorType, errorSlot);
    }

private:
    llvm::Module& module() const { return *builder.GetInsertBlock()->getModule(); }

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
        output(*builder.CreateCall(call, {list, index, slot, errorType, errorSlot}), 2);
        return slot;
    }
};

}
