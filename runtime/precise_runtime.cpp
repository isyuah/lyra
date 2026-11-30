#include "precise_heap.h"
#include "gc_trace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cinttypes>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <uv.h>

struct LyraGcRoot { void* value; };

namespace {

using lyraRuntime::PreciseHeap;
using namespace lyraRuntime::gc;

constexpr size_t nurseryMin = 1024 * 1024;
constexpr size_t nurseryMax = 4 * nurseryMin;

bool enabled(const char* setting) {
    auto* value = std::getenv(setting);
    return value && std::string_view(value) == "1";
}

struct Mutator {
    LyraGcStackFrame* roots{};
    std::array<std::pair<const void*, const LyraGcLayout*>, 128> recentStatics{};
    std::array<const void*, 128> dirty{};
    size_t dirtyCount{};
    const void* lastYoung{};
    size_t lastYoungBytes{};
    bool enrolled{}, active{};
    ~Mutator();
};

struct Profile {
    uint64_t allocated{}, reclaimed{}, promoted{}, minor{}, major{}, totalPause{}, maxPause{};
    size_t pauses{};
    std::array<uint64_t, 4096> samples{};
};

struct World {
    PreciseHeap heap;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Mutator*> mutators;
    std::unordered_set<LyraGcRoot*> roots;
    std::atomic<bool> requested{}, due{};
    size_t pendingBytes{}, sinceFull{};
    size_t nurseryBudget = nurseryMin;
    size_t majorBudget = 16 * 1024 * 1024;
    const bool stress = enabled("LYRA_GC_STRESS");
    const bool verify = enabled("LYRA_GC_VERIFY_YOUNG");
    const bool generations = verify || !enabled("LYRA_GC_FULL_ONLY");
    const bool profileEnabled = enabled("LYRA_GC_STATS");
    Profile profile;

    bool stopped() const {
        return std::ranges::none_of(mutators, &Mutator::active);
    }

    void account(size_t bytes) {
        if (profileEnabled) profile.allocated += bytes;
        pendingBytes += bytes;
        sinceFull += bytes;
        if (pendingBytes >= (stress ? 4096 : nurseryBudget)) due.store(true, std::memory_order_relaxed);
    }
};

void report();

World& world() {
    static auto* state = [] {
        auto* instance = new World;
        if (instance->profileEnabled && std::atexit(report) != 0) reject("could not register GC reporting", "runtime");
        return instance;
    }();
    return *state;
}

thread_local Mutator thread;

void report() {
    auto& state = world();
    std::lock_guard lock(state.mutex);
    auto& profile = state.profile;
    auto count = std::min(profile.pauses, profile.samples.size());
    std::sort(profile.samples.begin(), profile.samples.begin() + count);
    auto percentile = [&](size_t rank) { return count ? profile.samples[(count * rank + 99) / 100 - 1] : 0; };
    uv_rusage_t usage;
    char peakRss[32] = "null";
    if (uv_getrusage(&usage) == 0) std::snprintf(peakRss, sizeof(peakRss), "%" PRIu64, usage.ru_maxrss * 1024);
    std::fprintf(stderr, "LYRA_GC_STATS {\"allocatedBytes\":%" PRIu64 ",\"heapBytes\":%zu,\"heapFreeBytes\":%zu"
        ",\"collections\":%zu,\"minorCollections\":%" PRIu64 ",\"majorCollections\":%" PRIu64
        ",\"promotedBytes\":%" PRIu64 ",\"reclaimedBytes\":%" PRIu64 ",\"peakRssBytes\":%s"
        ",\"pauseNs\":{\"count\":%zu,\"samples\":%zu,\"total\":%" PRIu64 ",\"max\":%" PRIu64
        ",\"p50\":%" PRIu64 ",\"p95\":%" PRIu64 ",\"p99\":%" PRIu64 "}}\n",
        profile.allocated, state.heap.reservedBytes(), state.heap.reservedBytes() - (profile.allocated - profile.reclaimed),
        profile.pauses, profile.minor, profile.major, profile.promoted, profile.reclaimed, peakRss,
        profile.pauses, count, profile.totalPause, profile.maxPause, percentile(50), percentile(95), percentile(99));
}

void flushWrites(World& state, Mutator& mutator) {
    for (size_t index = 0; index < mutator.dirtyCount; ++index) state.heap.writeBarrier(mutator.dirty[index]);
    mutator.dirtyCount = 0;
}

void deactivate(World& state) {
    flushWrites(state, thread);
    thread.lastYoungBytes = 0;
    thread.active = false;
    if (state.requested.load(std::memory_order_relaxed)) state.changed.notify_all();
}

void activate(World& state, std::unique_lock<std::mutex>& lock) {
    state.changed.wait(lock, [&] { return !state.requested.load(std::memory_order_relaxed); });
    thread.active = true;
}

void enroll(World& state, std::unique_lock<std::mutex>& lock) {
    state.mutators.push_back(&thread);
    thread.enrolled = true;
    activate(state, lock);
}

void requireActive(World& state, std::unique_lock<std::mutex>& lock) {
    if (!thread.enrolled) enroll(state, lock);
    else if (!thread.active) reject("managed access from a blocked thread", "runtime");
}

void detach(World& state, Mutator& mutator) {
    if (mutator.roots) reject("unbalanced root frame", "thread exit");
    flushWrites(state, mutator);
    std::erase(state.mutators, &mutator);
    mutator.lastYoungBytes = 0;
    mutator.active = mutator.enrolled = false;
    state.changed.notify_all();
}

Mutator::~Mutator() {
    if (!enrolled) return;
    auto& state = world();
    std::lock_guard lock(state.mutex);
    detach(state, *this);
}

void collect(bool forceFull) {
    auto& state = world();
    std::unique_lock lock(state.mutex);
    requireActive(state, lock);
    while (state.requested.load(std::memory_order_relaxed)) {
        deactivate(state);
        activate(state, lock);
        if (!forceFull && !state.due.load(std::memory_order_relaxed)) return;
    }
    if (!forceFull && !state.due.load(std::memory_order_relaxed)) return;
    auto start = state.profileEnabled ? uv_hrtime() : 0;
    state.requested.store(true, std::memory_order_release);
    deactivate(state);
    state.changed.wait(lock, [&] { return state.stopped(); });

    std::vector<const void*> roots;
    auto visit = [&](const void* root, const char*) { if (root) roots.push_back(root); };
    for (auto* root : state.roots) visit(root->value, "strong root");
    for (auto* mutator : state.mutators) traceStack(mutator->roots, visit);

    bool full = forceFull || !state.generations || state.sinceFull >= state.majorBudget;
    auto cycle = state.heap.collect(full ? PreciseHeap::Collection::Full : PreciseHeap::Collection::Young, roots, state.verify);
    state.nurseryBudget = std::max(nurseryMin, 2 * std::min(cycle.youngSurvivorBytes, nurseryMax / 2));
    if (full) {
        state.sinceFull = 0;
        state.majorBudget = std::max<size_t>(16 * 1024 * 1024, state.heap.reservedBytes());
    }
    state.pendingBytes = 0;
    state.due.store(false, std::memory_order_relaxed);
    state.requested.store(false, std::memory_order_release);
    thread.active = true;
    state.changed.notify_all();

    if (state.profileEnabled) {
        auto& profile = state.profile;
        auto elapsed = uv_hrtime() - start;
        profile.samples[profile.pauses++ % profile.samples.size()] = elapsed;
        profile.totalPause += elapsed;
        profile.maxPause = std::max(profile.maxPause, elapsed);
        profile.reclaimed += cycle.reclaimedBytes;
        profile.promoted += cycle.promotedBytes;
        if (full) ++profile.major; else ++profile.minor;
    }
    lock.unlock();
    for (auto finalizer : cycle.finalizers) {
        finalizer.call(finalizer.object, nullptr);
        lock.lock();
        state.heap.finishFinalizer(finalizer.object);
        lock.unlock();
    }
}

void noteAllocation(World& state, const void* object, size_t bytes) {
    state.account(bytes);
    if (bytes < PreciseHeap::largeObjectBytes) {
        thread.lastYoung = object;
        thread.lastYoungBytes = bytes;
    }
}

}

void* lyraGcAllocArray(const LyraGcLayout* layout, size_t count) {
    auto& state = world();
    std::unique_lock lock(state.mutex);
    requireActive(state, lock);
    auto* object = state.heap.allocate(*layout, count);
    noteAllocation(state, object, std::max<size_t>(1, layout->size * count));
    return object;
}

void* lyraGcAllocDescribed(const LyraGcLayout* layout) { return lyraGcAllocArray(layout, 1); }

void* lyraGcAllocAtomic(size_t bytes) {
    auto& state = world();
    std::unique_lock lock(state.mutex);
    requireActive(state, lock);
    auto* object = state.heap.allocateAtomic(bytes);
    noteAllocation(state, object, std::max<size_t>(1, bytes));
    return object;
}

void lyraGcDescribeStatic(const void* object, const LyraGcLayout* layout) {
    auto index = (reinterpret_cast<uintptr_t>(object) >> 3) % thread.recentStatics.size();
    auto entry = std::pair{object, layout};
    if (thread.recentStatics[index] == entry) return;
    auto& state = world();
    std::lock_guard lock(state.mutex);
    state.heap.describeStatic(object, *layout);
    thread.recentStatics[index] = entry;
}

void lyraGcImmortal(const void* value) {
    static constexpr LyraGcLayout atom{0, 0, nullptr, "static data", LYRA_GC_LAYOUT_OBJECT, nullptr};
    lyraGcDescribeStatic(value, &atom);
}

void lyraGcPushRoots(LyraGcStackFrame* frame, const void* const* locations, size_t count, const uint32_t* asyncPc, const char* unclassified) {
    *frame = {thread.roots, locations, count, asyncPc, unclassified};
    thread.roots = frame;
}

void lyraGcPopRoots(LyraGcStackFrame* frame) {
    if (thread.roots != frame) reject("unbalanced root frame", "stack");
    thread.roots = frame->previous;
}

int lyraGcEnterWorker() {
    if (thread.active) return 0;
    auto& state = world();
    std::unique_lock lock(state.mutex);
    if (thread.enrolled) { activate(state, lock); return 2; }
    enroll(state, lock);
    return 1;
}

void lyraGcLeaveWorker(int registration) {
    if (!registration) return;
    auto& state = world();
    std::lock_guard lock(state.mutex);
    if (registration == 2) deactivate(state);
    else detach(state, thread);
}

int lyraGcBlockEnter() {
    if (!thread.active) return 0;
    auto& state = world();
    std::lock_guard lock(state.mutex);
    deactivate(state);
    return 1;
}

void lyraGcBlockLeave(int suspended) {
    if (!suspended) return;
    auto& state = world();
    std::unique_lock lock(state.mutex);
    activate(state, lock);
}

void lyraGcPoll() {
    auto& state = world();
    if (state.requested.load(std::memory_order_acquire) || state.due.load(std::memory_order_relaxed)) collect(false);
}

void lyraGcCollect() { collect(true); }

void lyraGcKeepAlive(const void* object) { asm volatile("" : : "g"(object) : "memory"); }

void lyraGcFinalizeUnordered(void* object, LyraGcFinalizer finalize) {
    auto& state = world();
    std::lock_guard lock(state.mutex);
    state.heap.finalizeUnordered(object, finalize);
}

LyraGcRoot* lyraGcRootCreate(void* value) {
    auto& state = world();
    std::lock_guard lock(state.mutex);
    auto* root = new LyraGcRoot{value};
    state.roots.insert(root);
    return root;
}

void* lyraGcRootGet(const LyraGcRoot* root) { return root->value; }

void lyraGcRootDrop(LyraGcRoot* root) {
    auto& state = world();
    std::lock_guard lock(state.mutex);
    state.roots.erase(root);
    delete root;
}

void lyraGcWriteBarrier(const void* address) {
    if (reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(thread.lastYoung) < thread.lastYoungBytes) return;
    auto& state = world();
    if (!state.generations) return;
    if (thread.dirtyCount && thread.dirty[thread.dirtyCount - 1] == address) return;
    if (thread.dirtyCount == thread.dirty.size()) {
        std::lock_guard lock(state.mutex);
        flushWrites(state, thread);
    }
    thread.dirty[thread.dirtyCount++] = address;
}

void lyraGcFinishFrame(void* frame) {
    if (!frame) return;
    auto& state = world();
    std::lock_guard lock(state.mutex);
    state.heap.finishFrame(frame);
}
