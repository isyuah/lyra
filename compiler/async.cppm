module;
#include <cstdint>
#include <algorithm>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <llvm/ADT/STLExtras.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/Local.h>

export module lyra.async;
import lyra.exceptions;
import lyra.gc_layout;

namespace lyra {
namespace {

using Builder = llvm::IRBuilder<>;

llvm::Module& moduleAt(Builder& builder) { return *builder.GetInsertBlock()->getModule(); }

llvm::FunctionCallee runtime(Builder& builder, llvm::StringRef name, llvm::Type* result, std::initializer_list<llvm::Type*> inputs) {
    return moduleAt(builder).getOrInsertFunction(name, llvm::FunctionType::get(result, inputs, false));
}

llvm::Value* cancellationRequested(Builder& builder, llvm::Value* task) {
    auto* requested = builder.CreateCall(runtime(builder, "lyraTaskCancelRequested", builder.getInt32Ty(), {builder.getPtrTy()}), {task});
    return builder.CreateIsNotNull(requested);
}

llvm::CallInst* marker(Builder& builder, llvm::StringRef name, llvm::Type* type, std::initializer_list<llvm::Value*> inputs) {
    auto& module = moduleAt(builder);
    std::vector<llvm::Type*> types;
    for (auto* input : inputs) types.push_back(input->getType());
    auto signature = llvm::FunctionType::get(type, types, false);
    auto* declaration = llvm::Function::Create(signature, llvm::Function::ExternalLinkage, name, module);
    declaration->addFnAttr("lyra.suspension", name);
    return builder.CreateCall(declaration, inputs);
}

void eraseMarker(llvm::CallInst* marker) {
    auto* declaration = marker->getCalledFunction();
    marker->eraseFromParent();
    declaration->eraseFromParent();
}

struct Site {
    llvm::CallInst* instruction;
    llvm::BasicBlock* resume;
    llvm::BasicBlock* read;
};

}

export llvm::Function* asyncBody(llvm::Function& factory, llvm::Type* result) {
    auto signature = llvm::FunctionType::get(result, factory.getFunctionType()->params(), false);
    return llvm::Function::Create(signature, llvm::Function::InternalLinkage, factory.getName() + ".body", factory.getParent());
}

export llvm::Value* asyncAwait(llvm::IRBuilder<>& builder, llvm::Type* result, llvm::Value* task, llvm::Value* errorSlot, llvm::Constant* site) {
    return marker(builder, "lyra.await", result, {task, errorSlot, site});
}

export llvm::Value* asyncAwaitOutcome(llvm::IRBuilder<>& builder, llvm::Value* task, llvm::Value* errorSlot, llvm::Constant* site) {
    return marker(builder, "lyra.awaitOutcome", builder.getInt32Ty(), {task, errorSlot, site});
}

export llvm::Value* asyncSpawn(llvm::IRBuilder<>& builder, llvm::Value* task, bool parallel = false) {
    return marker(builder, parallel ? "lyra.parallel" : "lyra.spawn", builder.getPtrTy(), {task});
}

export void asyncFailure(llvm::IRBuilder<>& builder, llvm::Value* error) {
    marker(builder, "lyra.fail", builder.getVoidTy(), {error});
}

export void asyncCancellation(llvm::IRBuilder<>& builder, llvm::Value* cleanup) {
    marker(builder, "lyra.cancel", builder.getVoidTy(), {cleanup});
}

export llvm::Value* nativeExitCode(llvm::IRBuilder<>& builder, llvm::Value* result) {
    return builder.CreateCall(runtime(builder, "lyraExitCode", builder.getInt32Ty(), {builder.getInt64Ty()}), {result});
}

export llvm::Value* asyncEntry(llvm::IRBuilder<>& builder, llvm::Value* coldRoot, llvm::Value* cycleType,
        llvm::Type* resultType, bool commonError, llvm::Value* snapshotDirectory) {
    auto* pointer = builder.getPtrTy();
    auto* status = snapshotDirectory ? builder.CreateCall(runtime(builder, "lyraTaskRunRootWithSnapshot", builder.getInt32Ty(),
        {pointer, pointer, pointer}), {coldRoot, cycleType, snapshotDirectory}) :
        builder.CreateCall(runtime(builder, "lyraTaskRunRoot", builder.getInt32Ty(), {pointer, pointer}), {coldRoot, cycleType});
    if (!resultType) return status;
    auto* start = builder.GetInsertBlock();
    auto* main = start->getParent();
    auto* check = llvm::BasicBlock::Create(builder.getContext(), "root.result", main);
    auto* done = llvm::BasicBlock::Create(builder.getContext(), "root.done", main);
    builder.CreateCondBr(builder.CreateIsNull(status), check, done);
    builder.SetInsertPoint(check);
    auto* box = builder.CreateCall(runtime(builder, "lyraTaskOutcome", builder.getPtrTy(), {builder.getPtrTy()}), {coldRoot});
    auto* result = builder.CreateLoad(resultType, box);
    if (resultType->isIntegerTy(64)) {
        auto* code = nativeExitCode(builder, result);
        builder.CreateBr(done);
        builder.SetInsertPoint(done);
        auto* exit = builder.CreatePHI(builder.getInt32Ty(), 2);
        exit->addIncoming(status, start);
        exit->addIncoming(code, check);
        return exit;
    }
    auto* error = llvm::BasicBlock::Create(builder.getContext(), "root.error", main);
    builder.CreateCondBr(builder.CreateExtractValue(result, 0), done, error);
    builder.SetInsertPoint(error);
    auto* failed = builder.CreateCall(runtime(builder, commonError ? "lyraErrorReport" : "lyraReportStringError", builder.getInt32Ty(), {builder.getPtrTy()}), {builder.CreateExtractValue(result, 2)});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto* exit = builder.CreatePHI(builder.getInt32Ty(), 3);
    exit->addIncoming(status, start);
    exit->addIncoming(status, check);
    exit->addIncoming(failed, error);
    return exit;
}

namespace {

llvm::AllocaInst* scratch(Builder& builder, llvm::Type* type) {
    auto& entry = builder.GetInsertBlock()->getParent()->getEntryBlock();
    Builder prologue(&entry, entry.getFirstInsertionPt());
    return prologue.CreateAlloca(type);
}

}

export void copyShared(llvm::IRBuilder<>& builder, llvm::Value* destination, llvm::Value* source, llvm::Type* type) {
    auto* pointer = builder.getPtrTy();
    auto* copy = builder.CreateCall(runtime(builder, "lyraTaskSharedCopy", builder.getVoidTy(), {pointer, pointer, builder.getInt64Ty()}),
        {destination, source, llvm::ConstantExpr::getSizeOf(type)});
    copy->addFnAttr(llvm::Attribute::get(builder.getContext(), "lyra.shared.copy"));
}

export bool hasConcurrentLyraEntry(const llvm::Module& module) {
    // Reachable worker bodies and native callbacks can access Lyra storage from another thread.
    for (auto name : {"lyraTaskParallel", "lyraTaskSpawnOnWorker", "lyraTaskBlocking", "lyraCallbackRegister"}) {
        if (const auto* entry = module.getFunction(name); entry && !entry->use_empty()) return true;
    }
    return false;
}

export void elideUnsharedCopies(llvm::Module& module) {
    auto* copies = module.getFunction("lyraTaskSharedCopy");
    if (!copies || copies->use_empty()) return;
    for (auto* user : copies->users()) {
        const auto* copy = llvm::dyn_cast<llvm::CallInst>(user);
        if (!copy || !copy->hasFnAttr("lyra.shared.copy")) return;
    }
    for (auto* user : llvm::make_early_inc_range(copies->users())) {
        auto* copy = llvm::cast<llvm::CallInst>(user);
        Builder emit(copy);
        emit.CreateMemMove(copy->getArgOperand(0), llvm::MaybeAlign(), copy->getArgOperand(1), llvm::MaybeAlign(), copy->getArgOperand(2));
        copy->eraseFromParent();
    }
}

export llvm::Value* sharedRead(llvm::IRBuilder<>& builder, llvm::Type* type, llvm::Value* address) {
    auto* cell = scratch(builder, type);
    copyShared(builder, cell, address, type);
    return builder.CreateLoad(type, cell);
}

export void sharedWrite(llvm::IRBuilder<>& builder, llvm::Value* value, llvm::Value* address) {
    auto* cell = scratch(builder, value->getType());
    builder.CreateStore(value, cell);
    copyShared(builder, address, cell, value->getType());
}

export struct BlockingCode {
    llvm::Function* body;
    llvm::StructType* environment;
};

export BlockingCode blockingCode(llvm::Function& owner, llvm::Type* result, std::size_t captures, llvm::StringRef suffix = ".worker") {
    auto* pointer = llvm::PointerType::getUnqual(owner.getContext());
    auto* signature = llvm::FunctionType::get(result, std::vector<llvm::Type*>(captures + 1, pointer), false);
    auto* body = llvm::Function::Create(signature, llvm::Function::InternalLinkage, owner.getName() + suffix, owner.getParent());
    auto* environment = llvm::StructType::create(owner.getContext(), signature->params().take_front(captures), body->getName().str() + ".env");
    return {body, environment};
}

namespace {

std::pair<llvm::Value*, llvm::Value*> closureThunk(llvm::IRBuilder<>& builder, BlockingCode code, std::span<llvm::Value* const> cells,
        const GcShape* resultShape, NativeGcValues& roots) {
    bool boxResult = resultShape != nullptr;
    auto* pointer = builder.getPtrTy();
    GcShape shape;
    if constexpr (preciseRootsEnabled) shape = gcPointerFields(moduleAt(builder).getDataLayout(), code.environment, 0);
    auto* captured = cells.empty() ? llvm::ConstantPointerNull::get(pointer) : gcAllocate(builder, code.environment, shape, "worker captures");
    roots.rememberReference(captured);
    for (std::size_t index = 0; index < cells.size(); ++index) builder.CreateStore(cells[index], builder.CreateStructGEP(code.environment, captured, index));
    auto* thunk = llvm::Function::Create(llvm::FunctionType::get(pointer, std::vector<llvm::Type*>(boxResult ? 2 : 1, pointer), false), llvm::Function::InternalLinkage, code.body->getName() + ".call", &moduleAt(builder));
    Builder worker(llvm::BasicBlock::Create(builder.getContext(), "capture", thunk));
    std::vector<llvm::Value*> args;
    for (std::size_t index = 0; index < cells.size(); ++index) args.push_back(worker.CreateLoad(pointer, worker.CreateStructGEP(code.environment, thunk->getArg(0), index)));
    llvm::Value* errorSlot = boxResult ? static_cast<llvm::Value*>(thunk->getArg(1)) : NativeExceptions{worker}.outcomeSlot();
    args.push_back(errorSlot);
    auto* value = worker.CreateCall(code.body, args);
    auto* error = NativeExceptions{worker}.outcomeError(errorSlot);
    if (boxResult) {
        auto* success = llvm::BasicBlock::Create(builder.getContext(), "completed", thunk);
        auto* failure = llvm::BasicBlock::Create(builder.getContext(), "failed", thunk);
        worker.CreateCondBr(NativeExceptions{worker}.failed(errorSlot), failure, success);
        worker.SetInsertPoint(failure);
        worker.CreateRet(llvm::ConstantPointerNull::get(pointer));
        worker.SetInsertPoint(success);
        auto* boxed = gcAllocate(worker, value->getType(), *resultShape, "blocking task result");
        worker.CreateStore(value, boxed);
        worker.CreateRet(boxed);
    } else worker.CreateRet(error);
    return {thunk, captured};
}

}

export llvm::Value* blockingTask(llvm::IRBuilder<>& builder, BlockingCode code, std::span<llvm::Value* const> cells,
        const GcShape& resultShape, NativeGcValues& roots) {
    auto* pointer = builder.getPtrTy();
    auto [thunk, captured] = closureThunk(builder, code, cells, &resultShape, roots);
    auto* task = builder.CreateCall(runtime(builder, "lyraTaskBlocking", pointer, {pointer, pointer}), {thunk, captured});
    roots.rememberReference(task);
    return task;
}

export llvm::AllocaInst* cleanupStack(llvm::IRBuilder<>& builder) {
    auto* slot = scratch(builder, builder.getPtrTy());
    builder.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
    return slot;
}

export void pushCleanup(llvm::IRBuilder<>& builder, llvm::Value* stack, BlockingCode code, std::span<llvm::Value* const> cells, NativeGcValues& roots) {
    auto* pointer = builder.getPtrTy();
    auto [thunk, captured] = closureThunk(builder, code, cells, nullptr, roots);
    builder.CreateCall(runtime(builder, "lyraCleanupPush", builder.getVoidTy(), {pointer, pointer, pointer}), {stack, thunk, captured});
}

export llvm::Value* cleanupUntil(llvm::IRBuilder<>& builder, llvm::Value* stack, llvm::Value* mark = nullptr, llvm::Value* primary = nullptr) {
    auto* pointer = builder.getPtrTy();
    auto* none = llvm::ConstantPointerNull::get(pointer);
    return builder.CreateCall(runtime(builder, "lyraCleanupUntil", pointer, {pointer, pointer, pointer}), {stack, mark ? mark : none, primary ? primary : none});
}

export void lowerAsync(llvm::Function& factory, llvm::Function& body, NativeGcValues& roots, const GcShape& resultShape,
        llvm::AllocaInst* cleanups) {
    auto& context = factory.getContext();
    auto& module = *factory.getParent();
    Builder builder(context);
    auto* pointer = builder.getPtrTy();
    auto* noResult = builder.getVoidTy();
    auto* integer = builder.getInt32Ty();
    std::vector<llvm::CallInst*> waits, spawns, cancellations, failures;
    std::vector<llvm::PHINode*> phis;
    std::vector<llvm::ReturnInst*> returns;
    for (auto& instruction : llvm::instructions(body)) {
        if (auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction)) {
            auto* callee = call->getCalledFunction();
            if (callee && callee->hasFnAttribute("lyra.suspension")) {
                auto name = callee->getFnAttribute("lyra.suspension").getValueAsString();
                if (name == "lyra.await" || name == "lyra.awaitOutcome") waits.push_back(call);
                else if (name == "lyra.spawn" || name == "lyra.parallel") spawns.push_back(call);
                else if (name == "lyra.cancel") cancellations.push_back(call);
                else failures.push_back(call);
            }
        } else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&instruction)) phis.push_back(phi);
        else if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&instruction)) returns.push_back(ret);
    }

    std::vector<Site> sites;
    for (auto* wait : waits) {
        auto* resume = wait->getParent()->splitBasicBlock(wait, "await.check");
        auto* read = resume->splitBasicBlock(wait->getNextNode(), "await.value");
        sites.push_back({wait, resume, read});
    }
    auto* allocaPoint = &*body.getEntryBlock().getFirstInsertionPt();
    for (auto* phi : phis) {
        GcShape shape;
        if constexpr (preciseRootsEnabled) {
            shape = roots.shape(phi, module.getDataLayout());
            roots.forget(phi);
        }
        auto* slot = llvm::DemotePHIToStack(phi, allocaPoint);
        if constexpr (preciseRootsEnabled) if (slot) roots.slot(slot, std::move(shape));
    }
    std::vector<llvm::Instruction*> spills;
    for (auto& instruction : llvm::instructions(body)) {
        if (!llvm::isa<llvm::AllocaInst>(instruction) && !instruction.getType()->isVoidTy() && instruction.isUsedOutsideOfBlock(instruction.getParent()))
            spills.push_back(&instruction);
    }
    for (auto* value : spills) {
        GcShape shape;
        if constexpr (preciseRootsEnabled) shape = roots.shape(value, module.getDataLayout());
        auto* slot = llvm::DemoteRegToStack(*value, false, allocaPoint);
        if constexpr (preciseRootsEnabled) if (slot) roots.slot(slot, std::move(shape));
    }

    std::vector<llvm::Type*> fields{integer};
    for (auto& parameter : factory.args()) fields.push_back(parameter.getType());
    std::vector<llvm::AllocaInst*> slots, scratchSlots;
    for (auto& instruction : llvm::instructions(body)) if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
        assert(slot->isStaticAlloca() && !slot->isArrayAllocation());
        if (roots.isScratch(slot)) { scratchSlots.push_back(slot); continue; }
        slots.push_back(slot);
        fields.push_back(slot->getAllocatedType());
    }
    std::vector<llvm::DbgVariableIntrinsic*> debugVariables;
    for (auto& instruction : llvm::instructions(body))
        if (auto* variable = llvm::dyn_cast<llvm::DbgVariableIntrinsic>(&instruction)) debugVariables.push_back(variable);
    auto* frameType = llvm::StructType::create(context, fields, factory.getName().str() + ".frame");
    auto* step = llvm::Function::Create(llvm::FunctionType::get(noResult, {pointer, pointer}, false), llvm::Function::InternalLinkage, factory.getName() + ".step", module);
    step->setSubprogram(body.getSubprogram());
    body.setSubprogram(nullptr);
    builder.SetInsertPoint(llvm::BasicBlock::Create(context, "create.cold", &factory));
    const auto& abi = module.getDataLayout();
    const auto* frameLayout = abi.getStructLayout(frameType);
    auto cleanupOffset = cleanups ? frameLayout->getElementOffset(1 + factory.arg_size() +
        (std::find(slots.begin(), slots.end(), cleanups) - slots.begin())).getFixedValue() : 0;
    std::vector<GcShape> frameStates;
    GcShape cleanupShape;
    if constexpr (preciseRootsEnabled) {
        cleanupShape = gcNoReferences();
        if (cleanups) cleanupShape->push_back(cleanupOffset);
        auto coldShape = gcNoReferences();
        llvm::DenseMap<const llvm::Value*, std::uint64_t> offsets;
        unsigned index = 1;
        for (const auto& parameter : body.args()) {
            offsets[&parameter] = frameLayout->getElementOffset(index).getFixedValue();
            gcAddField(coldShape, abi, frameType, index++, roots.shape(&parameter, abi));
        }
        frameStates.push_back(std::move(coldShape));
        for (auto* slot : slots) offsets[slot] = frameLayout->getElementOffset(index++).getFixedValue();
        GcLiveness liveness(body, roots);
        for (const auto& site : sites) {
            auto shape = cleanupShape;
            for (const auto& location : liveness.atEntry(*site.resume)) {
                auto found = offsets.find(location.value);
                if (!location.offset || found == offsets.end()) { shape.reset(); break; }
                auto offset = found->second + *location.offset;
                if (!cleanups || offset != cleanupOffset) shape->push_back(offset);
            }
            frameStates.push_back(std::move(shape));
        }
    }
    auto* captured = gcAllocateFrame(builder, frameType, frameStates, cleanupShape);
    for (auto& parameter : factory.args()) builder.CreateStore(&parameter, builder.CreateStructGEP(frameType, captured, 1 + parameter.getArgNo()));
    auto* cold = builder.CreateCall(runtime(builder, preciseRootsEnabled ? "lyraTaskCreateDescribed" : "lyraTaskCreate", pointer,
        {pointer, pointer}), {step, captured});
    if (cleanups) builder.CreateCall(runtime(builder, "lyraTaskSetCleanupOffset", noResult, {pointer, builder.getInt64Ty()}), {cold, builder.getInt64(cleanupOffset)});
    builder.CreateRet(cold);
    if constexpr (preciseCollectorEnabled) {
        NativeGcValues factoryRoots;
        for (auto& parameter : factory.args()) factoryRoots.remember(&parameter, roots.shape(body.getArg(parameter.getArgNo()), abi));
        factoryRoots.rememberReference(captured);
        gcInstrumentRoots(factory, factoryRoots, nullptr, nullptr, true);
    }

    auto* dispatch = llvm::BasicBlock::Create(context, "dispatch", step);
    auto* select = llvm::BasicBlock::Create(context, "resume", step);
    auto* cancelled = llvm::BasicBlock::Create(context, "cancelled", step);
    auto* yield = llvm::BasicBlock::Create(context, "yield", step);
    auto* invalid = llvm::BasicBlock::Create(context, "invalid.pc", step);
    auto* initial = &body.getEntryBlock();
    step->splice(step->end(), &body);
    for (auto* slot : scratchSlots) slot->moveBefore(*dispatch, dispatch->end());
    builder.SetInsertPoint(dispatch);
    auto* task = step->getArg(0);
    auto* frame = step->getArg(1);
    roots.rememberReference(task);
    if constexpr (preciseRootsEnabled) roots.remember(frame, gcNoReferences());
    auto* pc = builder.CreateStructGEP(frameType, frame, 0);
    for (auto& parameter : body.args()) {
        auto* source = builder.CreateStructGEP(frameType, frame, 1 + parameter.getArgNo());
        auto* value = builder.CreateLoad(parameter.getType(), source);
        if constexpr (preciseRootsEnabled) {
            auto shape = roots.shape(&parameter, abi);
            roots.storage(source, parameter.getType(), shape);
            roots.remember(value, std::move(shape));
            roots.forget(&parameter);
        }
        parameter.replaceAllUsesWith(value);
    }
    unsigned field = 1 + factory.arg_size();
    std::vector<llvm::AllocaInst*> stackSlots;
    std::vector<llvm::Value*> frameSlots;
    llvm::Value* cleanupSlot = nullptr;
    for (auto* slot : slots) {
        auto* saved = builder.CreateStructGEP(frameType, frame, field++);
        llvm::Value* storage = saved;
        bool hasDebugLocation = false;
        for (auto* variable : debugVariables) for (auto* value : variable->location_ops()) if (value == slot) hasDebugLocation = true;
        if (hasDebugLocation) {
            builder.SetInsertPoint(dispatch);
            auto* local = builder.CreateAlloca(slot->getAllocatedType());
            if constexpr (preciseRootsEnabled) if (gcMayContainReference(slot->getAllocatedType()))
                builder.CreateStore(llvm::Constant::getNullValue(slot->getAllocatedType()), local);
            for (auto* variable : debugVariables) {
                bool located = false;
                for (auto* value : variable->location_ops()) if (value == slot) located = true;
                if (!located) continue;
                variable->replaceVariableLocationOp(slot, local);
                if (llvm::isa<llvm::DbgDeclareInst>(variable)) variable->moveBefore(*dispatch, dispatch->end());
            }
            stackSlots.push_back(local);
            frameSlots.push_back(saved);
            storage = local;
        }
        if constexpr (preciseRootsEnabled) {
            roots.storage(storage, slot->getAllocatedType(), roots.slot(slot));
            roots.forgetStorage(slot);
        }
        if (slot == cleanups) cleanupSlot = storage;
        slot->replaceAllUsesWith(storage);
        slot->eraseFromParent();
    }
    builder.SetInsertPoint(dispatch);
    builder.CreateCondBr(cancellationRequested(builder, task), cancelled, select);
    builder.SetInsertPoint(cancelled);
    builder.CreateCall(runtime(builder, "lyraTaskFinishCancelled", noResult, {pointer}), {task});
    builder.CreateRetVoid();
    builder.SetInsertPoint(yield);
    builder.CreateRetVoid();
    builder.SetInsertPoint(invalid);
    builder.CreateUnreachable();
    builder.SetInsertPoint(select);
    auto* resumeState = builder.CreateLoad(integer, pc);
    setGcFrameRunning(builder, pc);
    auto* branch = builder.CreateSwitch(resumeState, invalid, sites.size() + 1);
    branch->addCase(builder.getInt32(0), initial);

    unsigned state = 0;
    for (auto site : sites) {
        auto* wait = site.instruction;
        auto* target = wait->getArgOperand(0);
        auto* restore = llvm::BasicBlock::Create(context, "await.restore", step, site.resume);
        Builder reload(context);
        reload.SetInsertPoint(restore);
        for (std::size_t index = 0; index < stackSlots.size(); ++index) {
            auto* type = stackSlots[index]->getAllocatedType();
            auto* value = reload.CreateLoad(type, frameSlots[index]);
            auto* store = reload.CreateStore(value, stackSlots[index]);
            if constexpr (preciseRootsEnabled) { roots.ignore(value); roots.ignore(store); }
        }
        reload.CreateBr(site.resume);
        site.resume->getTerminator()->eraseFromParent();
        std::vector<llvm::Instruction*> after;
        for (auto* next = wait->getNextNode(); next; next = next->getNextNode()) after.push_back(next);
        for (auto cursor = after.rbegin(); cursor != after.rend(); ++cursor) (*cursor)->moveBefore(&*site.read->getFirstInsertionPt());
        builder.SetInsertPoint(wait);
        auto* index = builder.getInt32(++state);
        branch->addCase(index, restore);
        gcWriteObject(builder, frame);
        builder.CreateStore(index, pc);
        for (std::size_t slot = 0; slot < stackSlots.size(); ++slot) {
            auto* type = stackSlots[slot]->getAllocatedType();
            auto* value = builder.CreateLoad(type, stackSlots[slot]);
            auto* store = builder.CreateStore(value, frameSlots[slot]);
            if constexpr (preciseRootsEnabled) { roots.ignore(value); roots.ignore(store); }
        }
        if constexpr (preciseRootsEnabled) {
            Builder running(&*site.read->getFirstInsertionPt());
            setGcFrameRunning(running, pc);
        }
        auto* errorSlot = wait->getArgOperand(1);
        auto* location = wait->getArgOperand(2);
        auto invokeAwait = [&](llvm::StringRef name) {
            if (llvm::isa<llvm::ConstantPointerNull>(location))
                return builder.CreateCall(runtime(builder, name, integer, {pointer, pointer, pointer}), {task, target, errorSlot});
            return builder.CreateCall(runtime(builder, (name + "At").str(), integer, {pointer, pointer, pointer, pointer}),
                {task, target, errorSlot, location});
        };
        if (wait->getCalledFunction()->getFnAttribute("lyra.suspension").getValueAsString() == "lyra.awaitOutcome") {
            auto* status = invokeAwait("lyraTaskAwaitOutcome");
            builder.CreateCondBr(builder.CreateIsNull(status), yield, site.read);
            wait->replaceAllUsesWith(status);
            eraseMarker(wait);
            continue;
        }
        auto* status = invokeAwait("lyraTaskAwaitValue");
        auto* success = llvm::BasicBlock::Create(context, "await.success", step);
        auto* failure = llvm::BasicBlock::Create(context, "await.failure", step);
        auto* outcome = builder.CreateSwitch(status, yield, 2);
        outcome->addCase(builder.getInt32(1), success);
        outcome->addCase(builder.getInt32(2), failure);
        builder.SetInsertPoint(success);
        auto* box = builder.CreateCall(runtime(builder, "lyraTaskOutcome", pointer, {pointer}), {target});
        roots.rememberReference(box);
        auto* result = builder.CreateLoad(wait->getType(), box);
        builder.CreateBr(site.read);
        builder.SetInsertPoint(failure);
        builder.CreateBr(site.read);
        builder.SetInsertPoint(&*site.read->getFirstInsertionPt());
        auto* value = builder.CreatePHI(wait->getType(), 2);
        value->addIncoming(result, success);
        value->addIncoming(llvm::Constant::getNullValue(wait->getType()), failure);
        if constexpr (preciseRootsEnabled) {
            auto shape = roots.shape(wait, abi);
            roots.remember(result, shape);
            roots.remember(value, std::move(shape));
            roots.forget(wait);
        }
        wait->replaceAllUsesWith(value);
        eraseMarker(wait);
    }
    for (auto* spawn : spawns) {
        builder.SetInsertPoint(spawn);
        auto parallel = spawn->getCalledFunction()->getFnAttribute("lyra.suspension").getValueAsString() == "lyra.parallel";
        auto start = runtime(builder, parallel ? "lyraTaskParallel" : "lyraTaskSpawn", pointer, {pointer, pointer});
        auto* started = builder.CreateCall(start, {task, spawn->getArgOperand(0)});
        roots.rememberReference(started);
        roots.forget(spawn);
        spawn->replaceAllUsesWith(started);
        eraseMarker(spawn);
    }
    for (auto* cancel : cancellations) {
        builder.SetInsertPoint(cancel);
        builder.CreateCall(runtime(builder, "lyraTaskFinishCancelledWithFailure", noResult, {pointer, pointer}), {task, cancel->getArgOperand(0)});
        builder.CreateRetVoid();
        cancel->getParent()->getTerminator()->eraseFromParent();
        eraseMarker(cancel);
    }
    for (auto* failure : failures) {
        builder.SetInsertPoint(failure);
        builder.CreateCall(runtime(builder, "lyraTaskFail", noResult, {pointer, pointer}), {task, failure->getArgOperand(0)});
        builder.CreateRetVoid();
        failure->getParent()->getTerminator()->eraseFromParent();
        eraseMarker(failure);
    }
    for (auto* ret : returns) {
        builder.SetInsertPoint(ret);
        auto* value = ret->getReturnValue();
        auto* box = gcAllocate(builder, value->getType(), resultShape, "task result");
        roots.rememberReference(box);
        builder.CreateStore(value, box);
        builder.CreateCall(runtime(builder, "lyraTaskComplete", noResult, {pointer, pointer}), {task, box});
        builder.CreateRetVoid();
        ret->eraseFromParent();
    }
    body.eraseFromParent();
    gcInstrumentRoots(*step, roots, cleanupSlot, pc, true);
}

}
