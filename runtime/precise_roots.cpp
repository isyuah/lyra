#include "precise_roots.h"
#include "managed.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

struct Layouts {
    std::mutex mutex;
    std::unordered_map<const void *, const LyraGcLayout *> byAddress;
};

thread_local LyraGcStackFrame *stackRoots;

Layouts& layouts() {
    static Layouts registry;
    return registry;
}

void remember(const void *object, const LyraGcLayout *layout) {
    auto& registry = layouts();
    std::lock_guard lock(registry.mutex);
    registry.byAddress.insert_or_assign(object, layout);
}

[[noreturn]] void reject(const char *message, const char *from) {
    std::fprintf(stderr, "Lyra precise roots: %s (%s)\n", message, from);
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
}

const void *readReference(const void *address) {
    const void *value;
    std::memcpy(&value, address, sizeof(value));
    return value;
}

}

void lyraGcForgetLayout(const void *object) {
    auto& registry = layouts();
    std::lock_guard lock(registry.mutex);
    registry.byAddress.erase(object);
}

void *lyraGcAllocDescribed(const LyraGcLayout *layout) {
    auto *object = lyraGcAlloc(layout->size);
    remember(object, layout);
    return object;
}

void lyraGcDescribeStatic(const void *object, const LyraGcLayout *layout) {
    remember(object, layout);
}

void lyraGcPushRoots(LyraGcStackFrame *frame, const void *const *locations, size_t count, const uint32_t *asyncPc) {
    *frame = {stackRoots, locations, count, asyncPc};
    stackRoots = frame;
}

void lyraGcPopRoots(LyraGcStackFrame *frame) {
    if (stackRoots != frame) reject("unbalanced root frame", "stack");
    stackRoots = frame->previous;
}

void lyraGcFinishFrame(void *frame) {
    if (!frame) return;
    auto& registry = layouts();
    std::lock_guard lock(registry.mutex);
    auto found = registry.byAddress.find(frame);
    if (found == registry.byAddress.end() || found->second->kind != LYRA_GC_LAYOUT_FRAME) return;
    uint32_t pc = LYRA_GC_FRAME_CLEANUP;
    std::memcpy(frame, &pc, sizeof(pc));
}

uint64_t lyraTestGcDecoy() {
    static const LyraGcLayout layout{sizeof(uint64_t), 0, nullptr, "decoy", LYRA_GC_LAYOUT_OBJECT, nullptr};
    static auto *const decoy = lyraGcRootCreate(lyraGcAllocDescribed(&layout));
    return reinterpret_cast<uintptr_t>(lyraGcRootGet(decoy));
}

int64_t lyraGcTraceClasses(const void *task, uint64_t decoy) {
    if (decoy != lyraTestGcDecoy()) reject("invalid decoy", "fixture");
    auto& registry = layouts();
    std::lock_guard lock(registry.mutex);
    const auto *ignored = reinterpret_cast<const void *>(static_cast<uintptr_t>(decoy));
    if (!registry.byAddress.contains(ignored)) reject("invalid decoy", "fixture");

    struct Edge { const void *object; const char *from; };
    std::vector<Edge> pending{{task, "Task root"}};
    for (auto *frame = stackRoots; frame; frame = frame->previous) {
        if (frame->asyncPc && *frame->asyncPc == LYRA_GC_FRAME_CLEANUP) continue;
        for (size_t index = 0; index < frame->count; ++index) {
            auto *location = frame->locations[index];
            if (!location) reject("unsupported object layout", "stack root");
            pending.push_back({readReference(location), "stack root"});
        }
    }
    std::unordered_set<const void *> seen;
    int64_t classes = 0;
    while (!pending.empty()) {
        auto [object, from] = pending.back();
        pending.pop_back();
        if (!object || !seen.insert(object).second) continue;
        if (object == ignored) reject("followed an address-shaped integer", from);
        auto found = registry.byAddress.find(object);
        if (found == registry.byAddress.end()) reject("unregistered object layout", from);
        const auto *layout = found->second;
        if (layout->kind == LYRA_GC_LAYOUT_FRAME) {
            uint32_t pc;
            std::memcpy(&pc, object, sizeof(pc));
            if (pc == LYRA_GC_FRAME_RUNNING) continue;
            const auto& frame = *layout->frame;
            if (pc == LYRA_GC_FRAME_CLEANUP) layout = frame.cleanup;
            else {
                if (pc >= frame.stateCount) reject("invalid async resume point", layout->name);
                layout = frame.states[pc];
            }
        }
        if (layout->kind == LYRA_GC_LAYOUT_OPAQUE) reject("unsupported object layout", layout->name);
        classes += layout->kind == LYRA_GC_LAYOUT_CLASS;
        for (size_t index = 0; index < layout->referenceCount; ++index) {
            auto offset = layout->referenceOffsets[index];
            if (offset > layout->size || sizeof(void *) > layout->size - offset) reject("invalid reference offset", layout->name);
            pending.push_back({readReference(static_cast<const unsigned char *>(object) + offset), layout->name});
        }
    }
    return classes;
}
