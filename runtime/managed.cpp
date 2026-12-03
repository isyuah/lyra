#include "managed.h"

#ifndef LYRA_PRECISE_GC
#define GC_THREADS
#include <gc/gc.h>
#endif
#include <algorithm>
#include <atomic>
#include <inttypes.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string_view>
#include <uv.h>

#include "strings.h"

#ifndef LYRA_PRECISE_GC
struct LyraGcRoot {
    void *value;
};
#endif

struct LyraCleanup {
    LyraCleanupCall call;
    void *environment;
    LyraCleanup *next;
};

struct LyraCallback {
    void* closure;
    void* function;
    void* fallback;
    std::atomic<LyraGcRoot*> root{};
    std::atomic<const LyraException*> error{};
};

namespace {

thread_local unsigned cancellationShields;

#ifndef LYRA_PRECISE_GC
uv_once_t initialization = UV_ONCE_INIT;

void *requireMemory(void *memory) {
    if (!memory) {
        fputs("Lyra runtime: managed allocation failed\n", stderr);
        abort();
    }
    return memory;
}

void *managedMemory(void *memory) {
    auto *object = requireMemory(memory);
#ifdef LYRA_TEST_PRECISE_ROOTS
    lyraGcForgetLayout(object);
#endif
    return object;
}

constexpr size_t pauseCapacity = 4096;
struct GcProfile {
    size_t pauses;
    uint64_t samples[pauseCapacity];
};
GcProfile *profile;
GC_word initialCollection;
uint64_t pauseStart, totalPause, maxPause;

void GC_CALLBACK recordGcEvent(GC_EventType event) {
    if (event == GC_EVENT_PRE_STOP_WORLD) {
        pauseStart = uv_hrtime();
    } else if (event == GC_EVENT_POST_START_WORLD) {
        const auto elapsed = uv_hrtime() - pauseStart;
        if (profile) profile->samples[profile->pauses++ % pauseCapacity] = elapsed;
        totalPause += elapsed;
        maxPause = std::max(maxPause, elapsed);
    }
}

void* GC_CALLBACK readGcStats(void* out) {
    GC_prof_stats_s heap;
    GC_get_prof_stats_unsafe(&heap, sizeof(heap));
    *static_cast<lyraRuntime::GcStats*>(out) = {
        .allocatedBytes = heap.allocd_bytes_before_gc + heap.bytes_allocd_since_gc,
        .heapBytes = heap.heapsize_full - heap.unmapped_bytes,
        .heapFreeBytes = heap.free_bytes_full - heap.unmapped_bytes,
        .collections = heap.gc_no - initialCollection,
        .totalPauseNs = totalPause,
        .maxPauseNs = maxPause,
    };
    return nullptr;
}

void reportGcProfile() {
    GC_set_on_collection_event(nullptr);
    lyraRuntime::GcStats stats;
    GC_call_with_alloc_lock(readGcStats, &stats);
    auto count = std::min(profile->pauses, pauseCapacity);
    std::sort(profile->samples, profile->samples + count);
    auto percentile = [count](size_t percent) -> uint64_t {
        return count ? profile->samples[(count * percent + 99) / 100 - 1] : 0;
    };
    uv_rusage_t usage;
    char peakRss[32] = "null";
    if (uv_getrusage(&usage) == 0) snprintf(peakRss, sizeof(peakRss), "%" PRIu64, usage.ru_maxrss * 1024);
    fprintf(stderr, "LYRA_GC_STATS {\"allocatedBytes\":%" PRIu64 ",\"heapBytes\":%" PRIu64
        ",\"heapFreeBytes\":%" PRIu64 ",\"collections\":%" PRIu64 ",\"peakRssBytes\":%s"
        ",\"pauseNs\":{\"count\":%zu,\"samples\":%zu,\"total\":%" PRIu64
        ",\"max\":%" PRIu64 ",\"p50\":%" PRIu64 ",\"p95\":%" PRIu64 ",\"p99\":%" PRIu64 "}}\n",
        stats.allocatedBytes, stats.heapBytes, stats.heapFreeBytes, stats.collections, peakRss,
        profile->pauses, count, stats.totalPauseNs, stats.maxPauseNs, percentile(50), percentile(95), percentile(99));
    free(profile);
}

void initialize() {
    GC_INIT();
    GC_allow_register_threads();
    GC_prof_stats_s heap;
    GC_get_prof_stats(&heap, sizeof(heap));
    initialCollection = heap.gc_no;
    if (auto *enabled = getenv("LYRA_GC_STATS"); enabled && std::string_view(enabled) == "1") {
        profile = ::new (requireMemory(malloc(sizeof(GcProfile)))) GcProfile{};
        if (atexit(reportGcProfile) != 0) {
            fputs("Lyra runtime: could not register GC profile reporting\n", stderr);
            abort();
        }
    }
    uv_hrtime();
    GC_set_on_collection_event(recordGcEvent);
}
#endif

}

#ifndef LYRA_PRECISE_GC
lyraRuntime::GcStats lyraRuntime::gcStats() {
    uv_once(&initialization, initialize);
    GcStats stats;
    GC_call_with_alloc_lock(readGcStats, &stats);
    return stats;
}

void *lyraGcAlloc(size_t bytes) {
    uv_once(&initialization, initialize);
    return managedMemory(GC_MALLOC(bytes ? bytes : 1));
}

void *lyraGcAllocAtomic(size_t bytes) {
    uv_once(&initialization, initialize);
    auto *memory = requireMemory(GC_MALLOC_ATOMIC(bytes ? bytes : 1));
#ifdef LYRA_TEST_PRECISE_ROOTS
    lyraGcDescribeAtomic(memory);
#endif
    return memory;
}

void *lyraGcAllocArray(const LyraGcLayout *layout, size_t count) {
    if (layout->size && count > SIZE_MAX / layout->size) abort();
    auto *object = lyraGcAlloc(layout->size * count);
#ifdef LYRA_TEST_PRECISE_ROOTS
    lyraGcDescribeArray(object, layout, count);
#endif
    return object;
}

void *lyraGcAllocDescribed(const LyraGcLayout *layout) { return lyraGcAllocArray(layout, 1); }

void lyraGcImmortal(const void *value) {
#ifdef LYRA_TEST_PRECISE_ROOTS
    lyraGcDescribeAtomic(value);
#else
    (void)value;
#endif
}

void lyraGcCollect() {
    uv_once(&initialization, initialize);
    GC_gcollect();
}

void lyraGcKeepAlive(const void *object) {
    GC_reachable_here(object);
}

void lyraGcFinalizeUnordered(void *object, LyraGcFinalizer finalize) {
    GC_REGISTER_FINALIZER_NO_ORDER(object, finalize, nullptr, nullptr, nullptr);
}

LyraGcRoot *lyraGcRootCreate(void *value) {
    uv_once(&initialization, initialize);
    return ::new (managedMemory(GC_MALLOC_UNCOLLECTABLE(sizeof(LyraGcRoot)))) LyraGcRoot{value};
}

void *lyraGcRootGet(const LyraGcRoot *root) {
    return root->value;
}

void lyraGcRootDrop(LyraGcRoot *root) {
    GC_FREE(root);
}
#endif

extern "C" const lyraRuntime::GcStats* lyraGcStats() {
    const auto snapshot = lyraRuntime::gcStats();
    auto* stats = lyraGcAllocTyped<lyraRuntime::GcStats>();
    *stats = snapshot;
    return stats;
}

extern "C" uint64_t lyraGcStatsAllocated(const lyraRuntime::GcStats* stats) { return stats->allocatedBytes; }
extern "C" uint64_t lyraGcStatsHeap(const lyraRuntime::GcStats* stats) { return stats->heapBytes; }
extern "C" uint64_t lyraGcStatsFree(const lyraRuntime::GcStats* stats) { return stats->heapFreeBytes; }
extern "C" uint64_t lyraGcStatsCollections(const lyraRuntime::GcStats* stats) { return stats->collections; }
extern "C" uint64_t lyraGcStatsTotalPause(const lyraRuntime::GcStats* stats) { return stats->totalPauseNs; }
extern "C" uint64_t lyraGcStatsMaxPause(const lyraRuntime::GcStats* stats) { return stats->maxPauseNs; }
extern "C" uint8_t lyraGcStatsGenerational(const lyraRuntime::GcStats* stats) { return stats->generational; }
extern "C" uint64_t lyraGcStatsMinor(const lyraRuntime::GcStats* stats) { return stats->minorCollections; }
extern "C" uint64_t lyraGcStatsMajor(const lyraRuntime::GcStats* stats) { return stats->majorCollections; }

void lyraCleanupPush(LyraCleanup **stack, LyraCleanupCall call, void *environment) {
    auto *memory = lyraGcAllocTyped<LyraCleanup, offsetof(LyraCleanup, environment), offsetof(LyraCleanup, next)>();
    lyraRuntime::gcWrite(stack);
    *stack = ::new (memory) LyraCleanup{call, environment, *stack};
}

const LyraException *lyraCleanupUntil(LyraCleanup **stack, const LyraCleanup *mark, const LyraException *primary) {
    lyraCancellationShieldEnter();
    lyraRuntime::GcNativeRoots roots(mark, primary);
    while (*stack != mark) {
        auto *top = *stack;
        lyraRuntime::GcNativeRoots current(top);
        *stack = top->next;
        if (auto *failure = top->call(top->environment)) primary = lyraExceptionAddCleanupFailure(primary, failure);
    }
    lyraCancellationShieldLeave();
    return primary;
}

void lyraCancellationShieldEnter() { ++cancellationShields; }
void lyraCancellationShieldLeave() {
    if (!cancellationShields) abort();
    --cancellationShields;
}
int lyraCancellationShielded() { return cancellationShields != 0; }

#ifndef LYRA_PRECISE_GC
int lyraGcEnterWorker() {
    if (GC_thread_is_registered()) return 0;
    GC_stack_base base;
    if (GC_get_stack_base(&base) != GC_SUCCESS) abort();
    auto status = GC_register_my_thread(&base);
    if (status == GC_SUCCESS) return 1;
    if (status == GC_DUPLICATE) return 0;
    abort();
}

void lyraGcLeaveWorker(int registration) {
    if (registration && GC_unregister_my_thread() != GC_SUCCESS) abort();
}
#endif

extern "C" void* lyraPtrAllocate(int64_t bytes, const LyraException** error) {
    if (bytes >= 0) {
        if (auto* memory = malloc(bytes ? static_cast<size_t>(bytes) : 1)) return memory;
    }
    const std::string_view message = bytes < 0 ? "原生分配长度不能为负数" : "原生内存分配失败";
    *error = lyraExceptionCreate(lyraStringFromBytes(message.data(), message.size()));
    return nullptr;
}

extern "C" LyraCallback* lyraCallbackRegister(void* closure, void* function, void* fallback) {
    auto* memory = lyraGcAllocTyped<LyraCallback, offsetof(LyraCallback, closure), offsetof(LyraCallback, fallback), offsetof(LyraCallback, error)>();
    auto* callback = ::new (memory) LyraCallback{closure, function, fallback};
    callback->root.store(lyraGcRootCreate(callback));
    return callback;
}

extern "C" void* lyraCallbackContext(LyraCallback* callback) { return callback->root.load() ? callback : nullptr; }
extern "C" void* lyraCallbackFunction(const LyraCallback* callback) { return callback->root.load() ? callback->function : nullptr; }
extern "C" void* lyraCallbackClosure(const LyraCallback* callback) { return callback->closure; }
extern "C" void* lyraCallbackFallback(const LyraCallback* callback) { return callback->fallback; }

extern "C" void lyraCallbackClose(LyraCallback* callback) {
    if (auto* root = callback->root.exchange(nullptr)) {
        callback->closure = callback->fallback = nullptr;
        lyraGcRootDrop(root);
    }
}

extern "C" void lyraCallbackRecordError(LyraCallback* callback, const LyraException* error) {
    const LyraException* pending = nullptr;
    lyraRuntime::gcWrite(callback);
    callback->error.compare_exchange_strong(pending, error);
}

extern "C" const LyraException* lyraCallbackTakeError(LyraCallback* callback) { return callback->error.exchange(nullptr); }
