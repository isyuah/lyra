#ifndef LYRA_RUNTIME_MANAGED_H
#define LYRA_RUNTIME_MANAGED_H

#include <stddef.h>
#include "exceptions.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LyraGcRoot LyraGcRoot;
typedef struct LyraCleanup LyraCleanup;
typedef const LyraException *(*LyraCleanupCall)(void *environment);
typedef void (*LyraGcFinalizer)(void *object, void *data);

#ifndef LYRA_PRECISE_GC
void *lyraGcAlloc(size_t bytes);
#endif
void *lyraGcAllocAtomic(size_t bytes);
void lyraGcCollect(void);
void lyraGcKeepAlive(const void *object);
void lyraGcFinalizeUnordered(void *object, LyraGcFinalizer finalize);
LyraGcRoot *lyraGcRootCreate(void *value);
void *lyraGcRootGet(const LyraGcRoot *root);
void lyraGcRootDrop(LyraGcRoot *root);
void lyraCleanupPush(LyraCleanup **stack, LyraCleanupCall call, void *environment);
const LyraException *lyraCleanupUntil(LyraCleanup **stack, const LyraCleanup *mark, const LyraException *primary);
int lyraGcEnterWorker(void);
void lyraGcLeaveWorker(int registration);
#ifdef LYRA_PRECISE_GC
int lyraGcPollNeeded(void);
void lyraGcPoll(void);
int lyraGcBlockEnter(void);
void lyraGcBlockLeave(int suspended);
void lyraGcWriteBarrier(const void *address);
void lyraGcWriteRange(const void *address, size_t bytes);
void lyraGcWriteObject(const void *object);
#endif
void lyraCancellationShieldEnter(void);
void lyraCancellationShieldLeave(void);
int lyraCancellationShielded(void);

#ifdef __cplusplus
}

#include <array>
#include <type_traits>
#include "precise_roots.h"

void *lyraGcAllocArray(const LyraGcLayout *layout, size_t count);
void lyraGcImmortal(const void *value);

namespace lyraRuntime {

struct GcStats {
    uint64_t allocatedBytes{}, heapBytes{}, heapFreeBytes{}, collections{};
    uint64_t totalPauseNs{}, maxPauseNs{}, minorCollections{}, majorCollections{};
    bool generational{};
};

GcStats gcStats();

struct GcBlocking {
    GcBlocking() = default;
    GcBlocking(const GcBlocking&) = delete;
    GcBlocking& operator=(const GcBlocking&) = delete;
#ifdef LYRA_PRECISE_GC
    int suspended = lyraGcBlockEnter();
    ~GcBlocking() { lyraGcBlockLeave(suspended); }
#endif
};

struct GcCallbackScope {
    GcCallbackScope() = default;
    GcCallbackScope(const GcCallbackScope&) = delete;
    GcCallbackScope& operator=(const GcCallbackScope&) = delete;
#ifdef LYRA_PRECISE_GC
    int registration = lyraGcEnterWorker();
    ~GcCallbackScope() { lyraGcLeaveWorker(registration); }
#endif
};

template<class... Pointers>
class GcNativeRoots {
public:
    explicit GcNativeRoots(Pointers&... pointers) {
#ifdef LYRA_PRECISE_GC
        locations = {&pointers...};
        lyraGcPushRoots(&frame, locations.data(), locations.size(), nullptr, nullptr);
#else
        ((void)pointers, ...);
#endif
    }

#ifdef LYRA_PRECISE_GC
    ~GcNativeRoots() { lyraGcPopRoots(&frame); }
#endif
    GcNativeRoots(const GcNativeRoots&) = delete;
    GcNativeRoots& operator=(const GcNativeRoots&) = delete;

private:
#ifdef LYRA_PRECISE_GC
    LyraGcStackFrame frame;
    std::array<const void*, sizeof...(Pointers)> locations;
#endif
};

inline void gcWriteRange(const void* address, size_t bytes) {
#ifdef LYRA_PRECISE_GC
    lyraGcWriteRange(address, bytes);
#else
    (void)address;
    (void)bytes;
#endif
}

template<class Value>
inline void gcWrite(const Value* address) {
#ifdef LYRA_PRECISE_GC
    if constexpr (sizeof(Value) == sizeof(void*)) lyraGcWriteBarrier(address);
    else lyraGcWriteRange(address, sizeof(Value));
#else
    (void)address;
#endif
}

}

template<class Value, size_t... Offsets>
const LyraGcLayout* lyraGcTypeLayout() {
    static_assert(((Offsets + sizeof(void *) <= sizeof(Value)) && ...));
    static constexpr std::array<size_t, sizeof...(Offsets)> offsets{Offsets...};
    static constexpr LyraGcLayout layout{sizeof(Value), offsets.size(), offsets.data(), __PRETTY_FUNCTION__, LYRA_GC_LAYOUT_OBJECT, nullptr};
    return &layout;
}

template<class Value, size_t... Offsets>
Value *lyraGcAllocTyped(size_t count = 1) {
    return static_cast<Value *>(lyraGcAllocArray(lyraGcTypeLayout<Value, Offsets...>(), count));
}

template<class Pointer>
Pointer *lyraGcAllocRefs(size_t count = 1) {
    static_assert(std::is_pointer_v<Pointer>);
    return lyraGcAllocTyped<Pointer, 0>(count);
}

#endif

#endif
