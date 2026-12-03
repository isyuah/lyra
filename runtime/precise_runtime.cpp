#include "precise_heap.h"
#include "gc_trace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cinttypes>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <uv.h>

struct LyraGcRoot {
    void* value;
    LyraGcRoot* previous{};
    LyraGcRoot* next{};
};

namespace {

using lyraRuntime::PreciseHeap;
using namespace lyraRuntime::gc;

constexpr size_t mebibyte = 1024 * 1024;
constexpr size_t allocationBatchBytes = 4 * 1024;
constexpr size_t stressBudgetBytes = 4096, stressBatchBytes = stressBudgetBytes / 8;
constinit std::atomic<bool> collectionRequested{}, collectionDue{};

bool enabled(const char* setting) {
    auto* value = std::getenv(setting);
    return value && std::string_view(value) == "1";
}

size_t markThreads() {
    auto* value = std::getenv("LYRA_GC_MARK_THREADS");
    if (!value) {
#if UV_VERSION_HEX >= 0x012c00
        return std::clamp(uv_available_parallelism(), 1u, 4u);
#else
        return std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
#endif
    }
    std::string_view setting(value);
    size_t threads;
    const auto [end, error] = std::from_chars(setting.data(), setting.data() + setting.size(), threads);
    if (error != std::errc{} || end != setting.data() + setting.size() || !threads || threads > 64)
        reject("LYRA_GC_MARK_THREADS must be an integer from 1 to 64", "runtime");
    return threads;
}

size_t processHeapTarget() {
    auto memory = uv_get_total_memory();
    auto constrained = uv_get_constrained_memory();
    if (constrained && constrained != UINT64_MAX) memory = memory ? std::min(memory, constrained) : constrained;
    return memory ? std::max<size_t>(8 * mebibyte, memory / 2) : SIZE_MAX;
}

struct Pacer {
    static constexpr size_t nurseryMin = mebibyte, nurseryMax = 16 * mebibyte;
    static constexpr size_t initialHeapTarget = 64 * mebibyte;
    static constexpr size_t minimumOldGrowth = 8 * mebibyte;
    static constexpr uint64_t youngInterval = 40'000'000, pauseTarget = 4'000'000;

    const size_t processTarget = processHeapTarget();
    size_t nurseryBudget = nurseryMin, oldGrowthBudget = minimumOldGrowth;
    size_t heapTarget = std::min(initialHeapTarget, processTarget);
    size_t spentYoung{}, spentOld{}, oldGrowth{};
    uint64_t lastResume = uv_hrtime();
    double allocationRate{};

    void charge(size_t bytes, bool tenured) {
        if (tenured) {
            spentOld += bytes;
            oldGrowth += bytes;
        } else spentYoung += bytes;
    }

    bool majorDue(size_t heapBytes) const { return oldGrowth >= oldGrowthBudget || heapBytes >= heapTarget; }

    bool due(size_t heapBytes, bool stress) const {
        return majorDue(heapBytes) || (stress ? spentYoung + spentOld >= stressBudgetBytes : spentYoung >= nurseryBudget);
    }

    void finish(const PreciseHeap::Cycle& cycle, bool full, size_t heapBytes, uint64_t start, uint64_t prepared, uint64_t end) {
        if (full) {
            oldGrowth = 0;
            oldGrowthBudget = std::max(minimumOldGrowth, cycle.oldLiveCharge / 2);
            auto growth = std::max(initialHeapTarget / 4, heapBytes / 2);
            heapTarget = std::min(processTarget, std::max(initialHeapTarget, heapBytes + growth));
            heapTarget = std::max(heapTarget, heapBytes + 2 * mebibyte);
        } else oldGrowth += cycle.promotedCharge;

        auto rate = static_cast<double>(spentYoung) / std::max<uint64_t>(1, start - lastResume);
        allocationRate = allocationRate ? allocationRate * 0.6 + rate * 0.4 : rate;
        auto headroom = heapBytes < heapTarget ? (heapTarget - heapBytes) / 2 : 0;
        auto limit = std::clamp(headroom, nurseryMin, nurseryMax);
        auto desired = std::clamp(allocationRate * youngInterval, static_cast<double>(nurseryMin), static_cast<double>(limit));
        // Root preparation and dirty card scanning can dominate a pause even with a small nursery.
        auto fixed = std::min(prepared - start + cycle.rememberedNs, end - start);
        auto youngTime = end - start - fixed;
        auto youngTarget = std::max(pauseTarget / 2, pauseTarget - std::min(pauseTarget, fixed));
        if (!full && youngTime > youngTarget && spentYoung) {
            auto survivors = static_cast<double>(cycle.youngSurvivorCharge);
            auto pauseBound = (spentYoung + survivors) * youngTarget / youngTime - survivors;
            desired = std::min(desired, std::max(static_cast<double>(nurseryMin), pauseBound));
        }
        nurseryBudget = std::min(static_cast<size_t>(desired), nurseryBudget + nurseryBudget / 2);
        spentYoung = spentOld = 0;
        lastResume = end;
    }
};

struct Mutator {
    LyraGcStackFrame* roots{};
    PreciseHeap* barrierHeap{};
    PreciseHeap::Cache cache;
    std::array<std::pair<const void*, const LyraGcLayout*>, 128> recentStatics{};
    PreciseHeap::WriteCache writes;
    uintptr_t lastYoung{};
    size_t lastYoungBytes{};
    std::atomic<uint64_t> allocated{}, allocations{};
    std::atomic<bool> active{};
    bool enrolled{}, profiling{};

    void clearYoungCache() {
        lastYoungBytes = 0;
        writes.clear();
    }

    bool needsBarrier(const void* address) const {
        return barrierHeap && active.load(std::memory_order_relaxed) &&
            reinterpret_cast<uintptr_t>(address) - lastYoung >= lastYoungBytes;
    }
};

struct Profile {
    uint64_t reclaimed{}, promoted{};
    uint64_t allocations{}, slowAllocations{}, rendezvousNs{}, prepareNs{}, youngHeapNs{}, fullHeapNs{}, rememberedNs{};
    size_t pauses{};
    std::array<uint64_t, 4096> samples{};
};

struct World {
    PreciseHeap heap{markThreads()};
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Mutator*> mutators;
    std::mutex rootsMutex;
    LyraGcRoot* roots{};
    std::vector<const void*> stackRoots;
    Pacer pacer;
    const bool stress = enabled("LYRA_GC_STRESS");
    const bool verify = enabled("LYRA_GC_VERIFY_YOUNG");
    const bool generations = verify || !enabled("LYRA_GC_FULL_ONLY");
    const bool profileEnabled = enabled("LYRA_GC_STATS");
    lyraRuntime::GcStats counters{.generational = true};
    Profile profile;

    uint64_t allocatedBytes() const {
        auto total = counters.allocatedBytes;
        for (auto* mutator : mutators) total += mutator->allocated.load(std::memory_order_relaxed);
        return total;
    }

    bool stopped() const {
        return std::ranges::none_of(mutators, [](const Mutator* mutator) { return mutator->active.load(); });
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

constinit thread_local Mutator thread;

void report() {
    auto& state = world();
    std::lock_guard lock(state.mutex);
    auto& profile = state.profile;
    auto allocated = state.allocatedBytes();
    auto allocations = profile.allocations;
    for (auto* mutator : state.mutators) {
        allocations += mutator->allocations.load(std::memory_order_relaxed);
    }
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
        ",\"p50\":%" PRIu64 ",\"p95\":%" PRIu64 ",\"p99\":%" PRIu64 "}"
        ",\"allocation\":{\"count\":%" PRIu64 ",\"cached\":%" PRIu64 ",\"slow\":%" PRIu64 "}"
        ",\"pausePhaseNs\":{\"rendezvous\":%" PRIu64 ",\"prepare\":%" PRIu64 ",\"youngHeap\":%" PRIu64 ",\"fullHeap\":%" PRIu64 "}"
        ",\"rememberedScanNs\":%" PRIu64
        ",\"pacing\":{\"nurseryBudgetBytes\":%zu,\"oldGrowthBudgetBytes\":%zu,\"spanBytes\":%zu,\"heapTargetBytes\":%zu}}\n",
        allocated, state.heap.reservedBytes(), state.heap.availableBytes(),
        profile.pauses, state.counters.minorCollections, state.counters.majorCollections, profile.promoted, profile.reclaimed, peakRss,
        profile.pauses, count, state.counters.totalPauseNs, state.counters.maxPauseNs, percentile(50), percentile(95), percentile(99),
        allocations, allocations - profile.slowAllocations, profile.slowAllocations, profile.rendezvousNs,
        profile.prepareNs, profile.youngHeapNs, profile.fullHeapNs, profile.rememberedNs, state.pacer.nurseryBudget, state.pacer.oldGrowthBudget,
        state.heap.spanBytes(), state.pacer.heapTarget);
}

void park() { thread.active.store(false); }

void activate(World& state, std::unique_lock<std::mutex>& lock) {
    state.changed.wait(lock, [] { return !collectionRequested.load(std::memory_order_relaxed); });
    thread.active.store(true);
}

void deactivate(World& state) {
    park();
    if (collectionRequested.load()) {
        std::lock_guard lock(state.mutex);
        state.changed.notify_all();
    }
}

void activate(World& state) {
    thread.active.store(true);
    if (!collectionRequested.load()) return;
    std::unique_lock lock(state.mutex);
    park();
    state.changed.notify_all();
    activate(state, lock);
}

void detach(World& state, Mutator& mutator) {
    if (mutator.roots) reject("unbalanced root frame", "thread exit");
    state.pacer.spentYoung -= state.heap.release(mutator.cache);
    state.counters.allocatedBytes += mutator.allocated.exchange(0, std::memory_order_relaxed);
    if (state.profileEnabled) {
        state.profile.allocations += mutator.allocations.exchange(0, std::memory_order_relaxed);
    }
    std::erase(state.mutators, &mutator);
    mutator.clearYoungCache();
    mutator.active.store(false, std::memory_order_relaxed);
    mutator.enrolled = false;
    state.changed.notify_all();
}

struct MutatorCleanup {
    ~MutatorCleanup() {
        if (!thread.enrolled) return;
        auto& state = world();
        std::lock_guard lock(state.mutex);
        detach(state, thread);
    }
};

void enroll(World& state, std::unique_lock<std::mutex>& lock) {
    // Register a TLS destructor only on enrollment. The common paths use constant-initialized TLS.
    static thread_local MutatorCleanup cleanup;
    state.mutators.push_back(&thread);
    thread.profiling = state.profileEnabled;
    thread.barrierHeap = state.generations ? &state.heap : nullptr;
    thread.enrolled = true;
    activate(state, lock);
}

void requireActive(World& state, std::unique_lock<std::mutex>& lock) {
    if (!thread.enrolled) enroll(state, lock);
    else if (!thread.active.load(std::memory_order_relaxed)) reject("managed access from a blocked thread", "runtime");
}

void collect(bool forceFull) {
    auto& state = world();
    std::unique_lock lock(state.mutex);
    requireActive(state, lock);
    while (collectionRequested.load(std::memory_order_relaxed)) {
        park();
        state.changed.notify_all();
        activate(state, lock);
        if (!forceFull && !collectionDue.load(std::memory_order_relaxed)) return;
    }
    if (!forceFull && !collectionDue.load(std::memory_order_relaxed)) return;
    auto start = uv_hrtime();
    collectionRequested.store(true);
    park();
    state.changed.wait(lock, [&] { return state.stopped(); });

    auto stopped = state.profileEnabled ? uv_hrtime() : 0;
    bool full = forceFull || !state.generations || state.pacer.majorDue(state.heap.spanBytes());
    auto& roots = state.stackRoots;
    roots.clear();
    auto visit = [&](const void* root, const char*) { if (root) roots.push_back(root); };
    std::unique_lock rootsLock(state.rootsMutex);
    for (auto* root = state.roots; root; root = root->next) visit(root->value, "strong root");
    for (auto* mutator : state.mutators) {
        mutator->clearYoungCache();
        state.pacer.spentYoung -= state.heap.release(mutator->cache);
        traceStack(mutator->roots, visit);
    }

    auto prepared = uv_hrtime();
    auto cycle = state.heap.collect(full ? PreciseHeap::Collection::Full : PreciseHeap::Collection::Young, roots,
        state.verify, state.profileEnabled);
    rootsLock.unlock();
    auto finished = uv_hrtime();
    state.pacer.finish(cycle, full, state.heap.spanBytes(), start, prepared, finished);
    collectionDue.store(false, std::memory_order_relaxed);
    thread.active.store(true);
    collectionRequested.store(false);
    state.changed.notify_all();

    const auto elapsed = uv_hrtime() - start;
    auto& counters = state.counters;
    ++counters.collections;
    ++(full ? counters.majorCollections : counters.minorCollections);
    counters.totalPauseNs += elapsed;
    counters.maxPauseNs = std::max(counters.maxPauseNs, elapsed);
    if (state.profileEnabled) {
        auto& profile = state.profile;
        profile.samples[profile.pauses++ % profile.samples.size()] = elapsed;
        profile.reclaimed += cycle.reclaimedBytes;
        profile.promoted += cycle.promotedBytes;
        profile.rendezvousNs += stopped - start;
        profile.prepareNs += prepared - stopped;
        (full ? profile.fullHeapNs : profile.youngHeapNs) += finished - prepared;
        profile.rememberedNs += cycle.rememberedNs;
    }
    lock.unlock();
    for (auto finalizer : cycle.finalizers) {
        finalizer.call(finalizer.object, nullptr);
        lock.lock();
        state.heap.finishFinalizer(finalizer.object);
        lock.unlock();
    }
}

void* noteAllocation(Mutator& mutator, size_t bytes, void* object) {
    mutator.allocated.store(mutator.allocated.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);
    if (mutator.profiling) {
        mutator.allocations.store(mutator.allocations.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    if (bytes < PreciseHeap::largeObjectBytes) {
        mutator.lastYoung = reinterpret_cast<uintptr_t>(object);
        mutator.lastYoungBytes = bytes;
    }
    return object;
}

[[gnu::noinline]] void* refill(Mutator& mutator, const PreciseHeap::Request& request) {
    auto& state = world();
    std::unique_lock lock(state.mutex);
    requireActive(state, lock);
    auto allocation = state.heap.allocate(request, &mutator.cache, state.stress ? stressBatchBytes : allocationBatchBytes);
    state.pacer.charge(allocation.chargedBytes, request.tenured());
    if (state.pacer.due(state.heap.spanBytes(), state.stress)) collectionDue.store(true, std::memory_order_relaxed);
    if (state.profileEnabled) ++state.profile.slowAllocations;
    return noteAllocation(mutator, request.bytes, allocation.object);
}

void* allocate(const PreciseHeap::Request& request) {
    auto& mutator = thread;
    if (mutator.active.load(std::memory_order_relaxed)) {
        if (auto* object = mutator.cache.take(request)) return noteAllocation(mutator, request.bytes, object);
    }
    return refill(mutator, request);
}

}

lyraRuntime::GcStats lyraRuntime::gcStats() {
    auto& state = world();
    std::lock_guard lock(state.mutex);
    auto snapshot = state.counters;
    snapshot.allocatedBytes = state.allocatedBytes();
    snapshot.heapBytes = state.heap.reservedBytes();
    snapshot.heapFreeBytes = state.heap.availableBytes();
    return snapshot;
}

void* lyraGcAllocArray(const LyraGcLayout* layout, size_t count) { return allocate({*layout, count}); }

void* lyraGcAllocDescribed(const LyraGcLayout* layout) {
    auto& mutator = thread;
    if (mutator.active.load(std::memory_order_relaxed)) {
        if (auto* object = mutator.cache.takeSingle(*layout)) return noteAllocation(mutator, std::max<size_t>(1, layout->size), object);
    }
    return refill(mutator, {*layout, 1});
}

void* lyraGcAllocAtomic(size_t bytes) { return allocate(PreciseHeap::Request::atomic(bytes)); }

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
    if (thread.active.load(std::memory_order_relaxed)) return 0;
    auto& state = world();
    if (thread.enrolled) { activate(state); return 2; }
    std::unique_lock lock(state.mutex);
    enroll(state, lock);
    return 1;
}

void lyraGcLeaveWorker(int registration) {
    if (!registration) return;
    auto& state = world();
    if (registration == 2) { deactivate(state); return; }
    std::lock_guard lock(state.mutex);
    detach(state, thread);
}

int lyraGcBlockEnter() {
    if (!thread.active.load(std::memory_order_relaxed)) return 0;
    deactivate(world());
    return 1;
}

void lyraGcBlockLeave(int suspended) {
    if (suspended) activate(world());
}

int lyraGcPollNeeded() {
    return collectionRequested.load(std::memory_order_acquire) || collectionDue.load(std::memory_order_relaxed);
}

void lyraGcPoll() {
    if (lyraGcPollNeeded()) collect(false);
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
    auto* root = new LyraGcRoot{value};
    std::lock_guard lock(state.rootsMutex);
    root->next = std::exchange(state.roots, root);
    if (root->next) root->next->previous = root;
    return root;
}

void* lyraGcRootGet(const LyraGcRoot* root) { return root->value; }

void lyraGcRootDrop(LyraGcRoot* root) {
    if (!root) return;
    auto& state = world();
    {
        std::lock_guard lock(state.rootsMutex);
        if (root->previous) root->previous->next = root->next;
        else state.roots = root->next;
        if (root->next) root->next->previous = root->previous;
    }
    delete root;
}

void lyraGcWriteBarrier(const void* address) {
    if (thread.needsBarrier(address)) thread.barrierHeap->writeBarrier(address, &thread.writes);
}

void lyraGcWriteRange(const void* address, size_t bytes) {
    if (thread.needsBarrier(address)) thread.barrierHeap->writeRange(address, bytes, &thread.writes);
}

void lyraGcWriteObject(const void* object) {
    if (thread.needsBarrier(object)) thread.barrierHeap->writeObject(object, &thread.writes);
}
