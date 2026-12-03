module;
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <llvm/ADT/BitVector.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/StringSwitch.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "../runtime/precise_roots.h"

export module lyra.gc_layout;

export namespace lyra {

#if defined(LYRA_TEST_PRECISE_ROOTS) || defined(LYRA_PRECISE_GC)
inline constexpr bool preciseRootsEnabled = true;
#else
inline constexpr bool preciseRootsEnabled = false;
#endif
#ifdef LYRA_PRECISE_GC
inline constexpr bool preciseCollectorEnabled = true;
#else
inline constexpr bool preciseCollectorEnabled = false;
#endif

using GcShape = std::optional<std::vector<std::uint64_t>>;
enum class GcObject { Value = LYRA_GC_LAYOUT_OBJECT, Class = LYRA_GC_LAYOUT_CLASS };

GcShape gcNoReferences() { return std::vector<std::uint64_t>{}; }
GcShape gcReference() { return std::vector<std::uint64_t>{0}; }

bool gcMayContainReference(llvm::Type* type) {
    if (type->getScalarType()->isPointerTy()) return true;
    if (auto* structure = llvm::dyn_cast<llvm::StructType>(type)) {
        for (auto* field : structure->elements()) if (gcMayContainReference(field)) return true;
    }
    if (auto* array = llvm::dyn_cast<llvm::ArrayType>(type)) return gcMayContainReference(array->getElementType());
    return false;
}

void gcAddField(GcShape& shape, const llvm::DataLayout& abi, llvm::StructType* type, unsigned index, const GcShape& field) {
    if (!field) { shape.reset(); return; }
    if (!shape || field->empty()) return;
    const auto base = abi.getStructLayout(type)->getElementOffset(index).getFixedValue();
    for (auto offset : *field) shape->push_back(base + offset);
}

GcShape gcPointerFields(const llvm::DataLayout& abi, llvm::StructType* type, unsigned first) {
    auto shape = gcNoReferences();
    const auto* layout = abi.getStructLayout(type);
    for (auto index = first; index < type->getNumElements(); ++index) shape->push_back(layout->getElementOffset(index).getFixedValue());
    return shape;
}

struct NativeGcValues {
    struct Storage { llvm::Type* type; GcShape shape; };
    struct Address { const llvm::Value* base; std::optional<std::uint64_t> offset; };

    void remember(const llvm::Value* value, GcShape shape) {
        if constexpr (preciseRootsEnabled) {
            if (!llvm::isa<llvm::Constant>(value) && gcMayContainReference(value->getType())) values[value] = std::move(shape);
        }
    }
    void rememberReference(const llvm::Value* value) {
        if constexpr (preciseRootsEnabled) remember(value, gcReference());
    }
    void forget(const llvm::Value* value) {
        if constexpr (preciseRootsEnabled) values.erase(value);
    }
    void slot(const llvm::AllocaInst* address, GcShape shape) {
        storage(address, address->getAllocatedType(), std::move(shape));
    }
    void scratch(const llvm::AllocaInst* address, GcShape shape) {
        scratchSlots.insert(address);
        slot(address, std::move(shape));
    }
    bool isScratch(const llvm::AllocaInst* address) const { return scratchSlots.contains(address); }
    void referenceSlot(const llvm::AllocaInst* address) {
        if constexpr (preciseRootsEnabled) slot(address, gcReference());
    }
    GcShape slot(const llvm::AllocaInst* address) const {
        if (!gcMayContainReference(address->getAllocatedType())) return gcNoReferences();
        auto found = slots.find(address);
        return found == slots.end() ? std::nullopt : found->second.shape;
    }
    void storage(const llvm::Value* address, llvm::Type* type, GcShape shape) {
        if constexpr (preciseRootsEnabled) slots[address] = Storage{type, std::move(shape)};
    }
    void forgetStorage(const llvm::Value* address) { slots.erase(address); }
    void ignore(const llvm::Instruction* instruction) { ignored.insert(instruction); }
    bool ignores(const llvm::Instruction* instruction) const { return ignored.contains(instruction); }
    bool classified(const llvm::Value* value) const { return values.contains(value); }

    std::optional<Storage> storage(const llvm::Value* address) const {
        if (auto found = slots.find(address); found != slots.end()) return found->second;
        if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(address)) return Storage{alloca->getAllocatedType(), slot(alloca)};
        return std::nullopt;
    }

    Address address(const llvm::Value* pointer, const llvm::DataLayout& abi) const {
        std::optional<std::uint64_t> offset = 0;
        while (!slots.contains(pointer) && !classified(pointer)) {
            const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(pointer);
            if (!gep) break;
            llvm::APInt delta(abi.getIndexTypeSizeInBits(gep->getType()), 0);
            if (!gep->accumulateConstantOffset(abi, delta)) offset.reset();
            else if (offset) *offset += delta.getZExtValue();
            pointer = gep->getPointerOperand();
        }
        return {pointer, offset};
    }

    GcShape shape(const llvm::Value* value, const llvm::DataLayout& abi) const {
        if (!gcMayContainReference(value->getType())) return gcNoReferences();
        if (auto found = values.find(value); found != values.end()) return found->second;
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value)) {
            auto address = this->address(load->getPointerOperand(), abi);
            if (auto source = storage(address.base); source && address.offset)
                return slice(source->shape, *address.offset, value->getType(), abi);
        }
        if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(value)) {
            auto* aggregate = extract->getAggregateOperand();
            auto offset = fieldOffset(aggregate->getType(), extract->getIndices(), abi);
            return slice(shape(aggregate, abi), offset, value->getType(), abi);
        }
        if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(value)) {
            auto aggregate = shape(insert->getAggregateOperand(), abi);
            auto* field = insert->getInsertedValueOperand();
            auto inserted = shape(field, abi);
            if (!aggregate || !inserted) return std::nullopt;
            auto offset = fieldOffset(value->getType(), insert->getIndices(), abi);
            auto size = abi.getTypeStoreSize(field->getType()).getFixedValue();
            std::erase_if(*aggregate, [&](auto reference) { return reference >= offset && reference - offset < size; });
            for (auto reference : *inserted) aggregate->push_back(offset + reference);
            return aggregate;
        }
        if (llvm::isa<llvm::ConstantPointerNull, llvm::ConstantAggregateZero, llvm::GlobalValue, llvm::UndefValue>(value)) return gcNoReferences();
        return std::nullopt;
    }

private:
    static std::uint64_t fieldOffset(llvm::Type* type, llvm::ArrayRef<unsigned> indices, const llvm::DataLayout& abi) {
        std::uint64_t offset = 0;
        for (auto index : indices) {
            if (auto* structure = llvm::dyn_cast<llvm::StructType>(type)) offset += abi.getStructLayout(structure)->getElementOffset(index).getFixedValue();
            else offset += index * abi.getTypeAllocSize(llvm::cast<llvm::ArrayType>(type)->getElementType()).getFixedValue();
            type = llvm::ExtractValueInst::getIndexedType(type, {index});
        }
        return offset;
    }

    static GcShape slice(const GcShape& source, std::uint64_t offset, llvm::Type* type, const llvm::DataLayout& abi) {
        if (!source) return std::nullopt;
        auto result = gcNoReferences();
        auto size = abi.getTypeStoreSize(type).getFixedValue();
        for (auto reference : *source) if (reference >= offset && reference - offset < size) result->push_back(reference - offset);
        return result;
    }

    llvm::DenseMap<const llvm::Value*, GcShape> values;
    llvm::DenseMap<const llvm::Value*, Storage> slots;
    llvm::DenseSet<const llvm::Instruction*> ignored;
    llvm::DenseSet<const llvm::AllocaInst*> scratchSlots;
};

struct GcLocation {
    llvm::Value* value;
    std::optional<std::uint64_t> offset;
    bool storage;
};

class GcLiveness {
public:
    GcLiveness(llvm::Function& function, const NativeGcValues& values)
        : function(function), values(values), abi(function.getParent()->getDataLayout()) {
        for (auto& argument : function.args()) number(argument);
        for (auto& instruction : llvm::instructions(function)) if (!values.ignores(&instruction)) number(instruction);
        for (auto& block : function) blocks[&block] = blocks.size();
        entries.resize(blocks.size(), llvm::BitVector(locations.size()));
        bool changed;
        do {
            changed = false;
            for (auto& block : llvm::reverse(function)) {
                auto live = liveOut(block);
                for (auto& instruction : llvm::reverse(block)) transfer(instruction, live);
                auto& entry = entries[blocks.lookup(&block)];
                if (entry != live) { entry = std::move(live); changed = true; }
            }
        } while (changed);
    }

    std::vector<GcLocation> atEntry(const llvm::BasicBlock& block) const { return describe(entries[blocks.lookup(&block)]); }

    template<typename Emit>
    void atCalls(llvm::Value* cleanup, Emit emit) const {
        for (auto& block : function) {
            auto live = liveOut(block);
            for (auto& instruction : llvm::reverse(block)) {
                transfer(instruction, live);
                auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
                if (!call || llvm::isa<llvm::IntrinsicInst>(call)) continue;
                auto roots = live;
                for (unsigned index = 0; index < call->arg_size(); ++index)
                    if (auto* output = callOutput(*call, index)) memory(roots, call->getArgOperand(index), output, true);
                if (cleanup) memory(roots, cleanup, llvm::PointerType::getUnqual(function.getContext()), true);
                if (roots.any() || preciseCollectorEnabled) emit(*call, describe(roots));
            }
        }
    }

private:
    using Range = std::pair<unsigned, unsigned>;

    void number(llvm::Value& value) {
        auto storage = values.storage(&value);
        auto shape = storage ? storage->shape : values.shape(&value, abi);
        if (shape && shape->empty()) return;
        auto first = static_cast<unsigned>(locations.size());
        if (shape) for (auto offset : *shape) locations.push_back({&value, offset, storage.has_value()});
        else locations.push_back({&value, std::nullopt, storage.has_value()});
        (storage ? slots : ssa)[&value] = {first, static_cast<unsigned>(locations.size())};
    }

    std::vector<GcLocation> describe(const llvm::BitVector& live) const {
        std::vector<GcLocation> result;
        for (auto root : live.set_bits()) result.push_back(locations[root]);
        return result;
    }

    void use(llvm::BitVector& live, const llvm::Value* value) const {
        if (!gcMayContainReference(value->getType())) return;
        if (value->getType()->isPointerTy()) value = values.address(value, abi).base;
        if (auto found = ssa.find(value); found != ssa.end()) live.set(found->second.first, found->second.second);
    }

    void memory(llvm::BitVector& live, const llvm::Value* pointer, llvm::Type* type, bool read,
                std::optional<std::uint64_t> bytes = std::nullopt) const {
        auto [base, offset] = values.address(pointer, abi);
        if (auto found = slots.find(base); found != slots.end()) {
            auto* storedType = values.storage(base)->type;
            auto size = bytes.value_or(abi.getTypeStoreSize(type ? type : storedType).getFixedValue());
            for (auto root = found->second.first; root < found->second.second; ++root) {
                const auto& location = locations[root];
                auto begin = location.offset.value_or(0);
                auto width = location.offset ? abi.getPointerSize() : abi.getTypeStoreSize(storedType).getFixedValue();
                if (read) {
                    if (!offset || (begin < *offset + size && *offset < begin + width)) live.set(root);
                } else if (offset && *offset <= begin && begin + width <= *offset + size) live.reset(root);
            }
        } else use(live, pointer);
    }

    static llvm::Type* region(const llvm::Value* pointer) {
        if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(pointer)) return gep->getResultElementType();
        return nullptr;
    }

    llvm::Type* callOutput(const llvm::CallBase& call, unsigned index) const {
        if (auto* type = call.getParamStructRetType(index)) return type;
        if (call.getAttributes().hasParamAttr(index, "lyra.gc.output")) return values.storage(call.getArgOperand(index))->type;
        const auto* callee = call.getCalledFunction();
        if (callee) {
            auto name = callee->getName();
            if ((index == 1 && callee->hasFnAttribute("lyra.suspension")) ||
                (index == 2 && (name == "lyraTaskAwaitValue" || name == "lyraTaskAwaitOutcome" ||
                    name == "lyraTaskAwaitValueAt" || name == "lyraTaskAwaitOutcomeAt")))
                return llvm::PointerType::getUnqual(call.getContext());
        }
        return nullptr;
    }

    void transfer(llvm::Instruction& instruction, llvm::BitVector& live) const {
        if (values.ignores(&instruction) || llvm::isa<llvm::DbgInfoIntrinsic>(instruction)) return;
        if (auto found = ssa.find(&instruction); found != ssa.end()) live.reset(found->second.first, found->second.second);
        if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
            if (auto found = slots.find(alloca); found != slots.end()) live.reset(found->second.first, found->second.second);
        } else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
            memory(live, load->getPointerOperand(), load->getType(), true);
        } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
            memory(live, store->getPointerOperand(), store->getValueOperand()->getType(), false);
            use(live, store->getValueOperand());
        } else if (auto* copy = llvm::dyn_cast<llvm::MemTransferInst>(&instruction)) {
            auto* bytes = llvm::cast<llvm::ConstantInt>(copy->getLength());
            memory(live, copy->getRawDest(), nullptr, false, bytes->getZExtValue());
            memory(live, copy->getRawSource(), nullptr, true, bytes->getZExtValue());
        } else if (auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
            if (auto* callee = call->getCalledFunction(); callee && callee->getName() == "lyraTaskSharedCopy") {
                auto* destination = call->getArgOperand(0);
                auto* source = call->getArgOperand(1);
                memory(live, destination, region(destination), false);
                memory(live, source, region(source), true);
                return;
            }
            for (unsigned index = 0; index < call->arg_size(); ++index)
                if (auto* output = callOutput(*call, index)) memory(live, call->getArgOperand(index), output, false);
            for (unsigned index = 0; index < call->arg_size(); ++index) {
                auto* operand = call->getArgOperand(index);
                if (!callOutput(*call, index)) {
                    if (operand->getType()->isPointerTy()) memory(live, operand, regionForArgument(operand), true);
                    else use(live, operand);
                }
            }
        } else if (!llvm::isa<llvm::PHINode>(instruction)) {
            for (auto& operand : instruction.operands()) use(live, operand.get());
        }
    }

    llvm::Type* regionForArgument(const llvm::Value* operand) const {
        return values.storage(operand) ? nullptr : region(operand);
    }

    llvm::BitVector liveOut(const llvm::BasicBlock& block) const {
        llvm::BitVector live(locations.size());
        for (auto* next : llvm::successors(&block)) {
            live |= entries[blocks.lookup(next)];
            for (auto& phi : next->phis()) use(live, phi.getIncomingValueForBlock(&block));
        }
        return live;
    }

    llvm::Function& function;
    const NativeGcValues& values;
    const llvm::DataLayout& abi;
    std::vector<GcLocation> locations;
    llvm::DenseMap<const llvm::Value*, Range> slots, ssa;
    llvm::DenseMap<const llvm::BasicBlock*, unsigned> blocks;
    std::vector<llvm::BitVector> entries;
};

}

namespace lyra {
namespace {

[[maybe_unused]] llvm::Constant* gcDescriptor(llvm::IRBuilder<>& builder, llvm::Type* type, const GcShape& shape, llvm::StringRef name,
        unsigned kind, llvm::Constant* frame = nullptr) {
    auto& module = *builder.GetInsertBlock()->getModule();
    auto* pointer = builder.getPtrTy();
    auto* sizeType = builder.getInt64Ty();
    auto* descriptor = llvm::StructType::get(builder.getContext(), {sizeType, sizeType, pointer, pointer, builder.getInt32Ty(), pointer});
    llvm::Constant* offsets = llvm::ConstantPointerNull::get(pointer);
    if (shape && !shape->empty()) {
        auto* entries = llvm::ConstantDataArray::get(builder.getContext(), llvm::ArrayRef(*shape));
        offsets = new llvm::GlobalVariable(module, entries->getType(), true, llvm::GlobalValue::PrivateLinkage, entries, "lyra.gc.offsets");
    }
    auto size = module.getDataLayout().getTypeAllocSize(type).getFixedValue();
    auto* fields = llvm::ConstantStruct::get(descriptor, {builder.getInt64(size), builder.getInt64(shape ? shape->size() : 0),
        offsets, builder.CreateGlobalStringPtr(name), builder.getInt32(shape ? kind : LYRA_GC_LAYOUT_OPAQUE),
        frame ? frame : llvm::ConstantPointerNull::get(pointer)});
    return new llvm::GlobalVariable(module, descriptor, true, llvm::GlobalValue::PrivateLinkage, fields, "lyra.gc.layout");
}

using InstructionNumbers = llvm::DenseMap<const llvm::Instruction*, std::size_t>;

[[maybe_unused]] std::string describeUnclassifiedRoot(const llvm::CallInst& call, const llvm::Value& root, const InstructionNumbers& numbers) {
    std::string description;
    llvm::raw_string_ostream text(description);
    auto operand = [&](const llvm::Value& value) {
        if (const auto* instruction = llvm::dyn_cast<llvm::Instruction>(&value)) {
            text << "instruction #" << numbers.find(instruction)->second << " (" << instruction->getOpcodeName() << ')';
        } else if (const auto* argument = llvm::dyn_cast<llvm::Argument>(&value)) {
            text << "argument #" << argument->getArgNo() + 1;
        } else {
            if (value.hasName()) text << '@' << value.getName();
            else text << "indirect target";
            return;
        }
        if (value.hasName()) text << " %" << value.getName();
    };
    text << call.getFunction()->getName() << " -> ";
    operand(*call.getCalledOperand()->stripPointerCasts());
    text << " (call #" << numbers.find(&call)->second << "): ";
    operand(root);
    return description;
}

}

export llvm::Value* gcAllocate(llvm::IRBuilder<>& builder, llvm::Type* type, const GcShape& shape, llvm::StringRef name,
        GcObject kind = GcObject::Value) {
    auto& module = *builder.GetInsertBlock()->getModule();
    if constexpr (preciseRootsEnabled) {
        auto* descriptor = gcDescriptor(builder, type, shape, name, static_cast<unsigned>(kind));
        return builder.CreateCall(module.getOrInsertFunction("lyraGcAllocDescribed", builder.getPtrTy(), builder.getPtrTy()), {descriptor});
    }
    return builder.CreateCall(module.getOrInsertFunction("lyraGcAlloc", builder.getPtrTy(), builder.getInt64Ty()), {llvm::ConstantExpr::getSizeOf(type)});
}

export llvm::Constant* gcValueLayout(llvm::IRBuilder<>& builder, llvm::Type* type, const GcShape& shape, llvm::StringRef name) {
    return gcDescriptor(builder, type, shape, name, LYRA_GC_LAYOUT_OBJECT);
}

export llvm::Value* gcBox(llvm::IRBuilder<>& builder, llvm::Value* value, const GcShape& shape, NativeGcValues* roots = nullptr) {
    auto* box = gcAllocate(builder, value->getType(), shape, "boxed value");
    if (roots) roots->rememberReference(box);
    builder.CreateStore(value, box);
    return box;
}

export void gcDescribeStatic(llvm::IRBuilder<>& builder, llvm::GlobalVariable* object, llvm::StringRef name) {
    if constexpr (preciseRootsEnabled) {
        auto& module = *object->getParent();
        auto* descriptor = gcDescriptor(builder, object->getValueType(), gcNoReferences(), name, LYRA_GC_LAYOUT_OBJECT);
        builder.CreateCall(module.getOrInsertFunction("lyraGcDescribeStatic", builder.getVoidTy(), builder.getPtrTy(), builder.getPtrTy()), {object, descriptor});
    }
}

export void setGcFrameRunning(llvm::IRBuilder<>& builder, llvm::Value* pc) {
    if constexpr (preciseRootsEnabled) builder.CreateStore(builder.getInt32(LYRA_GC_FRAME_RUNNING), pc);
}

export llvm::CallInst* gcSafePoint(llvm::IRBuilder<>& builder) {
    if constexpr (preciseCollectorEnabled) {
        auto& module = *builder.GetInsertBlock()->getModule();
        return builder.CreateCall(module.getOrInsertFunction("lyraGcPoll", builder.getVoidTy()));
    }
    return nullptr;
}

export void gcWriteBarrier(llvm::IRBuilder<>& builder, llvm::Value* address, llvm::Value* bytes) {
    if constexpr (preciseCollectorEnabled) {
        auto& module = *builder.GetInsertBlock()->getModule();
        if (const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(bytes); constant && constant->equalsInt(sizeof(void*)))
            builder.CreateCall(module.getOrInsertFunction("lyraGcWriteBarrier", builder.getVoidTy(), builder.getPtrTy()), {address});
        else {
            bytes = builder.CreateZExtOrTrunc(bytes, builder.getInt64Ty());
            builder.CreateCall(module.getOrInsertFunction("lyraGcWriteRange", builder.getVoidTy(), builder.getPtrTy(), builder.getInt64Ty()),
                {address, bytes});
        }
    }
}

export void gcWriteObject(llvm::IRBuilder<>& builder, llvm::Value* object) {
    if constexpr (preciseCollectorEnabled) {
        auto& module = *builder.GetInsertBlock()->getModule();
        builder.CreateCall(module.getOrInsertFunction("lyraGcWriteObject", builder.getVoidTy(), builder.getPtrTy()), {object});
    }
}

export bool gcDescribedAllocation(const llvm::CallBase& call) {
    const auto* callee = call.getCalledFunction();
    return callee && callee->isDeclaration() && callee->getName() == "lyraGcAllocDescribed" &&
        !call.hasFnAttr("lyra.gc.blocking");
}

export bool gcRuntimeNoSafepoint(const llvm::CallBase& call) {
    const auto* callee = call.getCalledFunction();
    if (!callee || !callee->isDeclaration() || call.hasFnAttr("lyra.gc.blocking")) return false;
    if (gcDescribedAllocation(call)) return true;
    return llvm::StringSwitch<bool>(callee->getName())
        .Cases("lyraGcDescribeStatic", "lyraGcWriteBarrier", "lyraGcWriteRange", "lyraGcWriteObject", true)
        .Cases("lyraGcPushRoots", "lyraGcPopRoots", "lyraGcPollNeeded", true)
        .Cases("lyraTaskCreateDescribed", "lyraTaskSetCleanupOffset", "lyraTaskCreatedAt", "lyraTaskSharedCopy", true)
        .Cases("lyraTaskOutcome", "lyraTaskException", "lyraTaskState", true)
        .Cases("lyraStringEqual", "lyraStringLength", "lyraListSize", "lyraFrozenListSize", "lyraFrozenListData", true)
        .Cases("lyraListGet", "lyraListGetOrNone", "lyraListLastOrNone", "lyraFrozenListGet", true)
        .Cases("lyraListCreate", "lyraListAdd", "lyraListClear", "lyraListSet", "lyraListRemoveAt", "lyraListCheckIndex", true)
        .Cases("lyraListExtend", "lyraListExtendAny", "lyraListSlice", "lyraListSliceRange", true)
        .Cases("lyraHttpMethod", "lyraHttpDisconnected", "lyraHttpRouteDispatch", true)
        .Default(false);
}

export llvm::Value* gcAllocateFrame(llvm::IRBuilder<>& builder, llvm::StructType* type, llvm::ArrayRef<GcShape> states, const GcShape& cleanup) {
    if constexpr (preciseRootsEnabled) {
        auto& module = *builder.GetInsertBlock()->getModule();
        auto* pointer = builder.getPtrTy();
        auto name = type->getName().str();
        std::vector<llvm::Constant*> layouts;
        for (unsigned index = 0; index < states.size(); ++index)
            layouts.push_back(gcDescriptor(builder, type, states[index], name + " pc=" + std::to_string(index), LYRA_GC_LAYOUT_OBJECT));
        auto* array = llvm::ArrayType::get(pointer, layouts.size());
        auto* entries = new llvm::GlobalVariable(module, array, true, llvm::GlobalValue::PrivateLinkage,
            llvm::ConstantArray::get(array, layouts), "lyra.gc.states");
        auto* cleanupLayout = gcDescriptor(builder, type, cleanup, name + " cleanup", LYRA_GC_LAYOUT_OBJECT);
        auto* frameType = llvm::StructType::get(builder.getContext(), {builder.getInt64Ty(), pointer, pointer});
        auto* frame = new llvm::GlobalVariable(module, frameType, true, llvm::GlobalValue::PrivateLinkage,
            llvm::ConstantStruct::get(frameType, {builder.getInt64(states.size()), entries, cleanupLayout}), "lyra.gc.frame");
        auto* descriptor = gcDescriptor(builder, type, gcNoReferences(), name, LYRA_GC_LAYOUT_FRAME, frame);
        return builder.CreateCall(module.getOrInsertFunction("lyraGcAllocDescribed", pointer, pointer), {descriptor});
    }
    return gcAllocate(builder, type, std::nullopt, {});
}

export void gcInstrumentRoots(llvm::Function& function, const NativeGcValues& values, llvm::Value* cleanup = nullptr, llvm::Value* pc = nullptr,
        bool pollAllocations = false) {
    if constexpr (preciseRootsEnabled) {
        if (function.empty()) return;
        enum class Safepoint { Call, Allocation, Poll, Blocking };
        struct Site { llvm::CallInst* call; std::vector<GcLocation> roots; Safepoint kind; };
        std::vector<Site> sites;
        InstructionNumbers instructionNumbers;
        std::size_t capacity = 0;
        GcLiveness{function, values}.atCalls(cleanup, [&](llvm::CallInst& call, std::vector<GcLocation> roots) {
            auto kind = Safepoint::Call;
            if constexpr (preciseCollectorEnabled) {
                const auto* callee = call.getCalledFunction();
                if (call.hasFnAttr("lyra.gc.blocking")) kind = Safepoint::Blocking;
                else if (pollAllocations && gcDescribedAllocation(call)) kind = Safepoint::Allocation;
                else if (gcRuntimeNoSafepoint(call)) return;
                else if (callee && callee->getName() == "lyraGcPoll") kind = Safepoint::Poll;
            }
            if (roots.empty() && kind != Safepoint::Allocation && kind != Safepoint::Blocking) return;
            if (instructionNumbers.empty() && std::ranges::any_of(roots, [](const auto& root) { return !root.offset; })) {
                // Capture the original order before inserting root stores and splitting blocks.
                std::size_t number = 0;
                for (const auto& instruction : llvm::instructions(function)) instructionNumbers.try_emplace(&instruction, ++number);
            }
            capacity = std::max(capacity, roots.size());
            sites.push_back({&call, std::move(roots), kind});
        });
        if (sites.empty()) return;

        auto& module = *function.getParent();
        auto& block = function.getEntryBlock();
        llvm::IRBuilder<> entry(&block, block.getFirstInsertionPt());
        auto* pointer = entry.getPtrTy();
        auto* size = entry.getInt64Ty();
        auto* frameType = llvm::StructType::get(entry.getContext(), {pointer, pointer, size, pointer, pointer});
        auto* frame = entry.CreateAlloca(frameType, nullptr, "gc.roots");
        auto* array = llvm::ArrayType::get(pointer, capacity);
        auto* addresses = entry.CreateAlloca(array, nullptr, "gc.addresses");
        // Keep spill allocations in the entry block when an original instruction moves to a continuation.
        entry.SetInsertPoint(frame);
        auto push = module.getOrInsertFunction("lyraGcPushRoots", entry.getVoidTy(), pointer, pointer, size, pointer, pointer);
        auto pop = module.getOrInsertFunction("lyraGcPopRoots", entry.getVoidTy(), pointer);
        auto* null = llvm::ConstantPointerNull::get(pointer);
        llvm::DenseMap<llvm::Value*, llvm::AllocaInst*> spills;
        llvm::DenseSet<llvm::AllocaInst*> initialized;
        for (const auto& site : sites) {
            auto* call = site.call;
            llvm::IRBuilder<> builder(call);
            if (site.kind == Safepoint::Allocation || site.kind == Safepoint::Poll) {
                if (site.roots.empty()) { gcSafePoint(builder); continue; }
                // The slow branch registers roots before a mutator can park.
                auto pending = module.getOrInsertFunction("lyraGcPollNeeded", builder.getInt32Ty());
                auto* condition = builder.CreateIsNotNull(builder.CreateCall(pending));
                auto* resume = llvm::SplitBlockAndInsertIfThen(condition, call, false,
                    llvm::MDBuilder(module.getContext()).createBranchWeights(1, 1024));
                builder.SetInsertPoint(resume);
                if (site.kind == Safepoint::Allocation) call = gcSafePoint(builder);
                else call->moveBefore(resume);
                builder.SetInsertPoint(call);
            }
            llvm::DenseSet<llvm::Value*> saved;
            unsigned index = 0;
            llvm::Value* unclassified = null;
            for (const auto& root : site.roots) {
                llvm::Value* address = null;
                if (root.offset) {
                    address = root.value;
                    if (root.storage) {
                        if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(root.value); alloca && initialized.insert(alloca).second) {
                            llvm::IRBuilder<> init(alloca->getNextNode());
                            init.CreateStore(llvm::Constant::getNullValue(alloca->getAllocatedType()), alloca);
                        }
                    } else {
                        auto [found, inserted] = spills.try_emplace(root.value, nullptr);
                        if (inserted) found->second = entry.CreateAlloca(root.value->getType(), nullptr, "gc.value");
                        address = found->second;
                        if (saved.insert(root.value).second) builder.CreateStore(root.value, address);
                    }
                    if (*root.offset) address = builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), address, *root.offset);
                } else if (unclassified == null) {
                    auto description = describeUnclassifiedRoot(*site.call, *root.value, instructionNumbers);
                    unclassified = builder.CreateGlobalStringPtr(description);
                }
                builder.CreateStore(address, builder.CreateConstInBoundsGEP2_64(array, addresses, 0, index++));
            }
            if (!site.roots.empty()) builder.CreateCall(push, {frame, addresses, builder.getInt64(site.roots.size()), pc ? pc : null, unclassified});
            llvm::Value* suspended = nullptr;
            if (site.kind == Safepoint::Blocking) suspended = builder.CreateCall(module.getOrInsertFunction("lyraGcBlockEnter", entry.getInt32Ty()));
            builder.SetInsertPoint(call->getNextNode());
            if (suspended) builder.CreateCall(module.getOrInsertFunction("lyraGcBlockLeave", entry.getVoidTy(), entry.getInt32Ty()), {suspended});
            if (!site.roots.empty()) builder.CreateCall(pop, {frame});
        }
    }
}

}
