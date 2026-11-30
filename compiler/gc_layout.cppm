module;
#include <cstdint>
#include <llvm/ADT/DenseMap.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <optional>
#include <utility>
#include <vector>
#include "../runtime/precise_roots.h"

export module lyra.gc_layout;

export namespace lyra {

#ifdef LYRA_TEST_PRECISE_ROOTS
inline constexpr bool preciseRootsEnabled = true;
#else
inline constexpr bool preciseRootsEnabled = false;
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
    const auto base = abi.getStructLayout(type)->getElementOffset(index);
    for (auto offset : *field) shape->push_back(base + offset);
}

GcShape gcPointerFields(const llvm::DataLayout& abi, llvm::StructType* type, unsigned first) {
    auto shape = gcNoReferences();
    const auto* layout = abi.getStructLayout(type);
    for (auto index = first; index < type->getNumElements(); ++index) shape->push_back(layout->getElementOffset(index));
    return shape;
}

struct NativeGcValues {
    void remember(const llvm::Value* value, GcShape shape) {
        if constexpr (preciseRootsEnabled) {
            if (!llvm::isa<llvm::Constant>(value) && gcMayContainReference(value->getType())) values[value] = std::move(shape);
        }
    }
    void forget(const llvm::Value* value) {
        if constexpr (preciseRootsEnabled) values.erase(value);
    }
    void slot(const llvm::AllocaInst* address, GcShape shape) {
        if constexpr (preciseRootsEnabled) slots[address] = std::move(shape);
    }
    GcShape slot(const llvm::AllocaInst* address) const {
        if (!gcMayContainReference(address->getAllocatedType())) return gcNoReferences();
        auto found = slots.find(address);
        return found == slots.end() ? std::nullopt : found->second;
    }
    GcShape shape(const llvm::Value* value) const {
        if (!gcMayContainReference(value->getType())) return gcNoReferences();
        if (auto found = values.find(value); found != values.end()) return found->second;
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value)) {
            if (auto* storage = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand())) return slot(storage);
        }
        if (llvm::isa<llvm::ConstantPointerNull, llvm::ConstantAggregateZero, llvm::GlobalValue>(value)) return gcNoReferences();
        return std::nullopt;
    }

private:
    llvm::DenseMap<const llvm::Value*, GcShape> values;
    llvm::DenseMap<const llvm::AllocaInst*, GcShape> slots;
};

}

namespace lyra {
namespace {

[[maybe_unused]] llvm::Constant* gcDescriptor(llvm::IRBuilder<>& builder, llvm::Type* type, const GcShape& shape, llvm::StringRef name, GcObject kind) {
    auto& module = *builder.GetInsertBlock()->getModule();
    auto* pointer = builder.getPtrTy();
    auto* sizeType = builder.getInt64Ty();
    auto* descriptor = llvm::StructType::get(builder.getContext(), {sizeType, sizeType, pointer, pointer, builder.getInt32Ty()});
    llvm::Constant* offsets = llvm::ConstantPointerNull::get(pointer);
    if (shape && !shape->empty()) {
        auto* entries = llvm::ConstantDataArray::get(builder.getContext(), llvm::ArrayRef(*shape));
        offsets = new llvm::GlobalVariable(module, entries->getType(), true, llvm::GlobalValue::PrivateLinkage, entries, "lyra.gc.offsets");
    }
    auto size = module.getDataLayout().getTypeAllocSize(type).getFixedValue();
    auto* fields = llvm::ConstantStruct::get(descriptor, {builder.getInt64(size), builder.getInt64(shape ? shape->size() : 0),
        offsets, builder.CreateGlobalStringPtr(name), builder.getInt32(shape ? static_cast<unsigned>(kind) : LYRA_GC_LAYOUT_OPAQUE)});
    return new llvm::GlobalVariable(module, descriptor, true, llvm::GlobalValue::PrivateLinkage, fields, "lyra.gc.layout");
}

}

export llvm::Value* gcAllocate(llvm::IRBuilder<>& builder, llvm::Type* type, const GcShape& shape, llvm::StringRef name,
        GcObject kind = GcObject::Value) {
    auto& module = *builder.GetInsertBlock()->getModule();
    if constexpr (preciseRootsEnabled) {
        auto* descriptor = gcDescriptor(builder, type, shape, name, kind);
        return builder.CreateCall(module.getOrInsertFunction("lyraGcAllocDescribed", builder.getPtrTy(), builder.getPtrTy()), {descriptor});
    }
    return builder.CreateCall(module.getOrInsertFunction("lyraGcAlloc", builder.getPtrTy(), builder.getInt64Ty()), {llvm::ConstantExpr::getSizeOf(type)});
}

export void gcDescribeStaticClosure(llvm::IRBuilder<>& builder, llvm::GlobalVariable* closure) {
    if constexpr (preciseRootsEnabled) {
        auto& module = *closure->getParent();
        auto* descriptor = gcDescriptor(builder, closure->getValueType(), gcNoReferences(), "static closure", GcObject::Value);
        builder.CreateCall(module.getOrInsertFunction("lyraGcDescribeStatic", builder.getVoidTy(), builder.getPtrTy(), builder.getPtrTy()), {closure, descriptor});
    }
}

}
