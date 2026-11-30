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

uint64_t lyraTestGcDecoy() {
    static const LyraGcLayout layout{sizeof(uint64_t), 0, nullptr, "decoy", LYRA_GC_LAYOUT_OBJECT};
    static auto *const decoy = lyraGcRootCreate(lyraGcAllocDescribed(&layout));
    return reinterpret_cast<uintptr_t>(lyraGcRootGet(decoy));
}

int64_t lyraGcTraceClasses(const LyraGcRoot *root, uint64_t decoy) {
    if (decoy != lyraTestGcDecoy()) reject("invalid decoy", "fixture");
    auto& registry = layouts();
    std::lock_guard lock(registry.mutex);
    const auto *ignored = reinterpret_cast<const void *>(static_cast<uintptr_t>(decoy));
    if (!registry.byAddress.contains(ignored)) reject("invalid decoy", "fixture");

    struct Edge { const void *object; const char *from; };
    std::vector<Edge> pending{{lyraGcRootGet(root), "Task root"}};
    std::unordered_set<const void *> seen;
    int64_t classes = 0;
    while (!pending.empty()) {
        auto [object, from] = pending.back();
        pending.pop_back();
        if (!object || !seen.insert(object).second) continue;
        if (object == ignored) reject("followed an address-shaped integer", from);
        auto found = registry.byAddress.find(object);
        if (found == registry.byAddress.end()) reject("unregistered object layout", from);
        const auto& layout = *found->second;
        if (layout.kind == LYRA_GC_LAYOUT_OPAQUE) reject("unsupported object layout", layout.name);
        classes += layout.kind == LYRA_GC_LAYOUT_CLASS;
        for (size_t index = 0; index < layout.referenceCount; ++index) {
            auto offset = layout.referenceOffsets[index];
            const void *edge;
            if (offset > layout.size || sizeof(edge) > layout.size - offset) reject("invalid reference offset", layout.name);
            std::memcpy(&edge, static_cast<const unsigned char *>(object) + offset, sizeof(edge));
            pending.push_back({edge, layout.name});
        }
    }
    return classes;
}
