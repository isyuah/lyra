#include "precise_roots.h"
#include "gc_trace.h"
#include "managed.h"

#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using namespace lyraRuntime::gc;

struct Layouts {
    struct Allocation { const LyraGcLayout *layout; size_t count; };
    std::mutex mutex;
    std::unordered_map<const void *, Allocation> byAddress;
};

thread_local LyraGcStackFrame *stackRoots;

Layouts& layouts() {
    static Layouts registry;
    return registry;
}

}

void lyraGcForgetLayout(const void *object) {
    auto& registry = layouts();
    std::lock_guard lock(registry.mutex);
    registry.byAddress.erase(object);
}

void lyraGcDescribeArray(const void *object, const LyraGcLayout *layout, size_t count) {
    auto& registry = layouts();
    std::lock_guard lock(registry.mutex);
    registry.byAddress.insert_or_assign(object, Layouts::Allocation{layout, count});
}

void lyraGcDescribeAtomic(const void *object) {
    static const LyraGcLayout layout{0, 0, nullptr, "atomic", LYRA_GC_LAYOUT_OBJECT, nullptr};
    lyraGcDescribeStatic(object, &layout);
}

void lyraGcDescribeStatic(const void *object, const LyraGcLayout *layout) {
    lyraGcDescribeArray(object, layout, 1);
}

void lyraGcPushRoots(LyraGcStackFrame *frame, const void *const *locations, size_t count, const uint32_t *asyncPc, const char *unclassified) {
    *frame = {stackRoots, locations, count, asyncPc, unclassified};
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
    if (found == registry.byAddress.end() || found->second.layout->kind != LYRA_GC_LAYOUT_FRAME) return;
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
    auto visit = [&](const void *object, const char *from) { pending.push_back({object, from}); };
    traceStack(stackRoots, visit);
    std::unordered_set<const void *> seen;
    int64_t classes = 0;
    while (!pending.empty()) {
        auto [object, from] = pending.back();
        pending.pop_back();
        if (!object || !seen.insert(object).second) continue;
        if (object == ignored) reject("followed an address-shaped integer", from);
        auto found = registry.byAddress.find(object);
        if (found == registry.byAddress.end()) reject("unregistered object layout", from);
        auto [layout, count] = found->second;
        classes += layout->kind == LYRA_GC_LAYOUT_CLASS;
        traceObject(object, layout, count, visit);
    }
    return classes;
}
