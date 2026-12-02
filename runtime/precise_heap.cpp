#include "precise_heap.h"
#include "gc_trace.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <condition_variable>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace lyraRuntime {
namespace {

constexpr size_t spanSize = 32 * 1024;
constexpr auto spanAlignment = std::align_val_t(PreciseHeap::pageBytes);
constexpr size_t wordSlots = 64;
constexpr std::array<size_t, 32> sizeClasses{
    16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512,
    640, 768, 896, 1024, 1280, 1536, 1792, 2048, 2560, 3072, 3584, 4096, 5120, 6144, 7168, 8192
};
static_assert(spanSize / sizeClasses.front() / wordSlots <= 32);

constexpr unsigned strideShift = 32;
constexpr uint64_t strideUnit = uint64_t{1} << strideShift;
// For any span offset, rounding up the reciprocal adds less than 1 / stride to the quotient.
static_assert(spanSize * sizeClasses.back() < strideUnit);
constexpr auto strideReciprocals = [] {
    std::array<uint32_t, sizeClasses.size()> result{};
    for (size_t index = 0; index < result.size(); ++index) {
        auto stride = sizeClasses[index];
        result[index] = static_cast<uint32_t>((strideUnit + stride - 1) / stride);
    }
    return result;
}();

constexpr auto classesBySize = [] {
    std::array<uint8_t, sizeClasses.back() / 16> result{};
    for (size_t index = 0, bucket = 0; index < result.size(); ++index) {
        if ((index + 1) * 16 > sizeClasses[bucket]) ++bucket;
        result[index] = static_cast<uint8_t>(bucket);
    }
    return result;
}();

uint64_t lowBits(size_t count) { return count == wordSlots ? UINT64_MAX : (uint64_t{1} << count) - 1; }

void eachBit(uint64_t bits, const auto& visit) {
    while (bits) {
        auto index = std::countr_zero(bits);
        visit(static_cast<size_t>(index), uint64_t{1} << index);
        bits &= bits - 1;
    }
}

bool traces(const LyraGcLayout& layout) {
    return layout.referenceCount || layout.kind == LYRA_GC_LAYOUT_FRAME || layout.kind == LYRA_GC_LAYOUT_OPAQUE;
}

}

namespace gc {

struct Span {
    struct Slot { const LyraGcLayout* layout{}; uint16_t count{}; };
    struct Word { uint64_t used{}, young{}, aged{}, marked{}, checked{}, remembered{}, pending{}; };

    std::byte* memory;
    size_t bytes, stride;
    uint32_t bucket, reciprocal;
    size_t position{}, availableIndex = SIZE_MAX, freeWord{}, used{}, young{}, wideCount{};
    uint32_t pendingWords{}, rememberedWords{};
    bool listedYoung{}, listedRemembered{}, hasOld{};
    std::vector<Slot> slots;
    std::vector<Word> words;

    Span(size_t bytes, size_t stride, size_t bucket)
        : memory(static_cast<std::byte*>(::operator new(bytes, spanAlignment, std::nothrow))),
          bytes(bytes), stride(stride), bucket(static_cast<uint32_t>(bucket)),
          reciprocal(bucket == sizeClasses.size() ? 0 : strideReciprocals[bucket]),
          slots(bytes / stride), words((slots.size() + wordSlots - 1) / wordSlots) {
        if (!memory) reject("managed allocation failed", "heap");
    }

    ~Span() { ::operator delete(memory, spanAlignment); }
    bool dedicated() const { return bucket == sizeClasses.size(); }
    uintptr_t base() const { return reinterpret_cast<uintptr_t>(memory); }
    void* address(size_t index) const { return memory + index * stride; }
    size_t count(size_t index) const { return dedicated() ? wideCount : slots[index].count; }
    size_t payload(size_t index) const { return std::max<size_t>(1, slots[index].layout->size * count(index)); }
    size_t footprint() const { return bytes + sizeof(Span) + slots.size() * sizeof(Slot) + words.size() * sizeof(Word); }
    uint64_t valid(size_t block) const { return lowBits(std::min(wordSlots, slots.size() - block * wordSlots)); }

    void* initialize(size_t index, const PreciseHeap::Request& request) {
        slots[index].layout = &request.layout;
        if (dedicated()) wideCount = request.count;
        else slots[index].count = request.layout.size ? static_cast<uint16_t>(request.count) : 0;
        auto* object = address(index);
        std::memset(object, 0, request.bytes);
        return object;
    }
};

}

namespace {

using gc::Span;

class PageIndex {
    static constexpr unsigned levelBits = 12;
    static_assert(sizeof(uintptr_t) == 8 && PreciseHeap::pageBytes == 4096);

    template<class Entry, unsigned Shift, unsigned Bits = levelBits>
    struct Table {
        static constexpr size_t width = size_t{1} << Bits;
        std::array<std::atomic<Entry*>, width> entries{};
        size_t used{};

        ~Table() {
            if constexpr (Shift != 0) {
                if (used) for (auto& entry : entries) delete entry.load(std::memory_order_relaxed);
            }
        }

        static size_t index(uintptr_t page) { return (page >> Shift) & (width - 1); }

        Span* find(uintptr_t page) const {
            auto* entry = entries[index(page)].load(std::memory_order_acquire);
            if constexpr (Shift == 0) return entry;
            else return entry ? entry->find(page) : nullptr;
        }

        void add(uintptr_t page, Span& span, size_t& bytes) {
            auto& slot = entries[index(page)];
            if constexpr (Shift == 0) {
                slot.store(&span, std::memory_order_release);
                ++used;
            } else {
                if (auto* entry = slot.load(std::memory_order_relaxed)) entry->add(page, span, bytes);
                else {
                    auto* child = new Entry;
                    child->add(page, span, bytes);
                    slot.store(child, std::memory_order_release);
                    ++used;
                    bytes += sizeof(Entry);
                }
            }
        }

        // Unlink and free empty tables while all mutators and marking workers are stopped.
        void erase(uintptr_t page, size_t& bytes) {
            auto& slot = entries[index(page)];
            if constexpr (Shift == 0) slot.store(nullptr, std::memory_order_relaxed);
            else {
                auto* entry = slot.load(std::memory_order_relaxed);
                entry->erase(page, bytes);
                if (entry->used) return;
                slot.store(nullptr, std::memory_order_relaxed);
                delete entry;
                bytes -= sizeof(Entry);
            }
            --used;
        }
    };

    using Leaf = Table<Span, 0>;
    using Branch = Table<Leaf, levelBits>;
    using Root = Table<Branch, 2 * levelBits>;
    using Upper = Table<Root, 3 * levelBits>;
    Root low;
    Table<Upper, 4 * levelBits, 4> high;
    size_t allocatedBytes{};

    // Most addresses fit in 48 bits and use three levels, including the page entry.
    static bool extended(uintptr_t page) { return page >> (3 * levelBits); }

public:
    Span* find(uintptr_t page) const { return extended(page) ? high.find(page) : low.find(page); }

    void add(uintptr_t page, Span& span) {
        if (extended(page)) high.add(page, span, allocatedBytes);
        else low.add(page, span, allocatedBytes);
    }

    void erase(uintptr_t page) {
        if (extended(page)) high.erase(page, allocatedBytes);
        else low.erase(page, allocatedBytes);
    }

    size_t bytes() const { return sizeof(*this) + allocatedBytes; }
};

struct Object {
    Span* span{};
    size_t index{};

    size_t block() const { return index / wordSlots; }
    uint64_t bit() const { return uint64_t{1} << (index % wordSlots); }
    Span::Word& word() const { return span->words[block()]; }
    bool young() const { return word().young & bit(); }
    const LyraGcLayout& layout() const { return *span->slots[index].layout; }
    void* address() const { return span->address(index); }
};

}

struct PreciseHeap::State {
    std::vector<std::unique_ptr<Span>> spans;
    std::array<std::vector<Span*>, sizeClassCount> available;
    std::array<Span*, sizeClassCount> spares{};
    PageIndex pages;
    std::unordered_map<const void*, const LyraGcLayout*> statics;
    std::unordered_map<void*, LyraGcFinalizer> finalizers;
    std::unordered_set<void*> finalizing;
    std::vector<Span*> nursery, remembered, work, empty;
    std::vector<Span::Word*> checked;
    size_t reserved{}, footprint{};

    Object find(const void* address) const {
        auto raw = reinterpret_cast<uintptr_t>(address);
        auto* span = pages.find(raw / pageBytes);
        if (!span) return {};
        auto offset = static_cast<uint64_t>(raw - span->base());
        auto index = static_cast<size_t>((offset * span->reciprocal) >> strideShift);
        if (index >= span->slots.size()) return {};
        Object object{span, index};
        return object.word().used & object.bit() ? object : Object{};
    }

    Object base(const void* address, const char* from) {
        auto object = find(address);
        if (!object.span || object.address() != address) gc::reject("unregistered object layout", from);
        return object;
    }

    void makeAvailable(Span& span) {
        auto& list = available[span.bucket];
        span.availableIndex = list.size();
        list.push_back(&span);
    }

    void removeAvailable(Span& span) {
        auto& list = available[span.bucket];
        list[span.availableIndex] = list.back();
        list.back()->availableIndex = span.availableIndex;
        list.pop_back();
        span.availableIndex = SIZE_MAX;
    }

    Span& addSpan(size_t bucket, size_t size) {
        bool dedicated = bucket == sizeClasses.size();
        if (size > SIZE_MAX - (pageBytes - 1)) gc::reject("managed allocation is too large", "heap");
        auto bytes = dedicated ? ((size + pageBytes - 1) / pageBytes) * pageBytes : spanSize;
        auto& span = *spans.emplace_back(std::make_unique<Span>(bytes, dedicated ? bytes : sizeClasses[bucket], bucket));
        span.position = spans.size() - 1;
        auto first = span.base() / pageBytes;
        for (size_t offset = 0; offset < bytes / pageBytes; ++offset) pages.add(first + offset, span);
        reserved += bytes;
        footprint += span.footprint();
        if (!dedicated) makeAvailable(span);
        return span;
    }

    Span& availableSpan(size_t bucket) {
        auto& list = available[bucket];
        if (list.empty()) return addSpan(bucket, sizeClasses[bucket]);
        if (list.back() == spares[bucket]) {
            if (list.size() > 1) return *list[list.size() - 2];
            spares[bucket] = nullptr;
        }
        return *list.back();
    }

    void discard(Span& span) {
        if (!span.dedicated()) {
            if (spares[span.bucket] == &span) spares[span.bucket] = nullptr;
            removeAvailable(span);
        }
        auto first = span.base() / pageBytes;
        for (size_t offset = 0; offset < span.bytes / pageBytes; ++offset) pages.erase(first + offset);
        reserved -= span.bytes;
        footprint -= span.footprint();
        auto position = span.position;
        if (position != spans.size() - 1) {
            spans.back()->position = position;
            spans[position] = std::move(spans.back());
        }
        spans.pop_back();
    }

    void remember(Object object, bool needed) {
        auto& span = *object.span;
        auto& word = object.word();
        auto blockBit = uint32_t{1} << object.block();
        if (needed) {
            word.remembered |= object.bit();
            span.rememberedWords |= blockBit;
            if (!span.listedRemembered) {
                span.listedRemembered = true;
                remembered.push_back(&span);
            }
        } else {
            word.remembered &= ~object.bit();
            if (!word.remembered) span.rememberedWords &= ~blockBit;
        }
    }

    struct Marking {
        State& heap;
        bool onlyYoung, verify = false;
        Span* scanning{};

        bool push(const void* address, const char* from) {
            if (!address) return false;
            auto object = heap.find(address);
            if (!object.span) {
                if (heap.statics.contains(address)) return false;
                gc::reject("unregistered object layout", from);
            }
            if (object.address() != address) gc::reject("unregistered object layout", from);
            auto& word = object.word();
            auto bit = object.bit();
            bool young = word.young & bit;
            if (onlyYoung && !young) return false;
            bool staysYoung = young && (!onlyYoung || !(word.aged & bit));
            auto& marked = verify ? word.checked : word.marked;
            if (marked & bit) return staysYoung;
            if (verify) {
                if (young && !(word.marked & bit)) gc::reject("missing old-to-young write barrier", object.layout().name);
                if (!marked) heap.checked.push_back(&word);
            }
            marked |= bit;
            if (!traces(object.layout())) return staysYoung;
            auto& span = *object.span;
            if (!span.pendingWords && scanning != &span) heap.work.push_back(&span);
            span.pendingWords |= uint32_t{1} << object.block();
            word.pending |= bit;
            return staysYoung;
        }

        bool scan(const void* address, const LyraGcLayout& layout, size_t count) {
            bool keepsYoung = false;
            gc::traceObject(address, &layout, count, [&](const void* child, const char* from) { keepsYoung |= push(child, from); });
            return keepsYoung;
        }

        bool scan(Object object) { return scan(object.address(), object.layout(), object.span->count(object.index)); }

        void roots(std::span<const void* const> roots) {
            for (auto* root : roots) push(root, "heap root");
            for (auto* object : heap.finalizing) push(object, "pending finalizer");
            for (const auto& [address, layout] : heap.statics) if (traces(*layout)) scan(address, *layout, 1);
        }

        void scanRemembered() {
            for (auto* span : heap.remembered) eachBit(span->rememberedWords, [&](size_t block, uint64_t) {
                eachBit(span->words[block].remembered, [&](size_t offset, uint64_t) {
                    Object object{span, block * wordSlots + offset};
                    heap.remember(object, scan(object));
                });
            });
        }

        void drain() {
            while (!heap.work.empty()) {
                scanning = heap.work.back();
                heap.work.pop_back();
                while (scanning->pendingWords) {
                    auto block = std::countr_zero(scanning->pendingWords);
                    scanning->pendingWords &= scanning->pendingWords - 1;
                    auto& word = scanning->words[block];
                    eachBit(std::exchange(word.pending, 0), [&](size_t offset, uint64_t bit) {
                        Object object{scanning, block * wordSlots + offset};
                        bool keepsYoung = scan(object);
                        if (!verify && (onlyYoung ? (word.aged & bit) != 0 : !object.young())) heap.remember(object, keepsYoung);
                    });
                }
            }
            scanning = nullptr;
        }
    };

    struct ParallelMark {
        struct Job {
            std::vector<Object> work, next, remembered;
        };

        State& heap;
        std::vector<Job> jobs;
        std::vector<std::thread> helpers;
        std::atomic<size_t> cursor{};
        std::mutex mutex;
        std::condition_variable workReady, workDone;
        size_t phase{}, finished{};
        bool stopping = false;

        ParallelMark(State& heap, size_t threads) : heap(heap), jobs(threads) {}

        ~ParallelMark() {
            {
                std::lock_guard lock(mutex);
                stopping = true;
            }
            workReady.notify_all();
            for (auto& thread : helpers) thread.join();
        }

        void start() {
            if (!helpers.empty()) return;
            helpers.reserve(jobs.size() - 1);
            for (size_t worker = 1; worker < jobs.size(); ++worker) helpers.emplace_back([this, worker] {
                std::unique_lock lock(mutex);
                size_t seen = 0;
                while (true) {
                    workReady.wait(lock, [&] { return stopping || phase != seen; });
                    if (stopping) return;
                    seen = phase;
                    lock.unlock();
                    scan(jobs[worker]);
                    lock.lock();
                    if (++finished == helpers.size()) workDone.notify_one();
                }
            });
        }

        bool push(Job& job, const void* address, const char* from) {
            if (!address) return false;
            auto object = heap.find(address);
            if (!object.span) {
                if (std::as_const(heap.statics).contains(address)) return false;
                gc::reject("unregistered object layout", from);
            }
            if (object.address() != address) gc::reject("unregistered object layout", from);
            const auto bit = object.bit();
            auto marked = std::atomic_ref(object.word().marked);
            if (!(marked.load(std::memory_order_relaxed) & bit) && !(marked.fetch_or(bit, std::memory_order_relaxed) & bit) &&
                traces(object.layout())) job.next.push_back(object);
            return object.young();
        }

        void roots(std::span<const void* const> roots) {
            auto& main = jobs.front();
            for (auto* root : roots) push(main, root, "heap root");
            for (auto* object : heap.finalizing) push(main, object, "pending finalizer");
            for (const auto& [address, layout] : heap.statics) if (traces(*layout))
                gc::traceObject(address, layout, 1, [&](const void* child, const char* from) { push(main, child, from); });
        }

        void scan(Job& job) {
            constexpr size_t batch = 32;
            while (true) {
                size_t begin = cursor.fetch_add(batch, std::memory_order_relaxed);
                size_t remaining = batch;
                for (const auto& source : jobs) {
                    if (begin >= source.work.size()) { begin -= source.work.size(); continue; }
                    auto count = std::min(remaining, source.work.size() - begin);
                    for (const auto& object : std::span(source.work).subspan(begin, count)) {
                        bool keepsYoung = false;
                        gc::traceObject(object.address(), &object.layout(), object.span->count(object.index),
                            [&](const void* child, const char* from) { keepsYoung |= push(job, child, from); });
                        if (keepsYoung && !object.young()) job.remembered.push_back(object);
                    }
                    remaining -= count;
                    if (!remaining) break;
                    begin = 0;
                }
                if (remaining == batch) return;
            }
        }

        void drain() {
            for (;;) {
                size_t ready = 0;
                for (auto& job : jobs) {
                    job.work.clear();
                    job.work.swap(job.next);
                    ready += job.work.size();
                }
                if (!ready) break;
                cursor.store(0, std::memory_order_relaxed);
                if (ready < 256) scan(jobs.front());
                else {
                    start();
                    {
                        std::lock_guard lock(mutex);
                        finished = 0;
                        ++phase;
                    }
                    workReady.notify_all();
                    scan(jobs.front());
                    std::unique_lock lock(mutex);
                    workDone.wait(lock, [&] { return finished == helpers.size(); });
                }
            }
            for (auto& job : jobs) {
                for (auto object : job.remembered) heap.remember(object, true);
                job.remembered.clear();
            }
        }
    };

    std::unique_ptr<ParallelMark> parallel;

    void clearRemembered() {
        for (auto* span : remembered) {
            eachBit(span->rememberedWords, [&](size_t index, uint64_t) { span->words[index].remembered = 0; });
            span->rememberedWords = 0;
            span->listedRemembered = false;
        }
        remembered.clear();
    }

    void sweep(Span& span, bool onlyYoung, bool profile, Cycle& cycle) {
        bool wasFull = span.used == span.slots.size();
        for (size_t block = 0; block < span.words.size(); ++block) {
            auto& word = span.words[block];
            auto liveYoung = word.marked & word.young;
            auto promoted = onlyYoung ? liveYoung & word.aged : 0;
            auto dead = (onlyYoung ? word.young : word.used) & ~word.marked;
            if (profile) {
                eachBit(dead, [&](size_t offset, uint64_t) { cycle.reclaimedBytes += span.payload(block * wordSlots + offset); });
                eachBit(promoted, [&](size_t offset, uint64_t) { cycle.promotedBytes += span.payload(block * wordSlots + offset); });
            }
            cycle.youngSurvivorCharge += std::popcount(liveYoung) * span.stride;
            cycle.promotedCharge += std::popcount(promoted) * span.stride;
            if (!onlyYoung) cycle.oldLiveCharge += std::popcount(word.marked & ~word.young) * span.stride;
            span.young -= std::popcount((dead & word.young) | promoted);
            if (dead) {
                span.used -= std::popcount(dead);
                span.freeWord = std::min(span.freeWord, block);
                word.used &= ~dead;
                word.remembered &= ~dead;
                if (!word.remembered) span.rememberedWords &= ~(uint32_t{1} << block);
            }
            word.young = liveYoung & ~promoted;
            word.aged = onlyYoung ? word.young : word.aged & liveYoung;
            word.marked = 0;
        }
        if (wasFull && span.used != span.slots.size() && !span.dedicated()) makeAvailable(span);
        span.hasOld = span.used != span.young;
        if (!span.used) empty.push_back(&span);
    }
};

PreciseHeap::Request::Request(const LyraGcLayout& layout, size_t count) : layout(layout), count(count) {
    static_assert(sizeClassCount == sizeClasses.size());
    if (layout.kind == LYRA_GC_LAYOUT_OPAQUE) gc::reject("unsupported object layout", layout.name);
    if (layout.kind == LYRA_GC_LAYOUT_FRAME && count != 1) gc::reject("invalid async frame allocation", layout.name);
    if (__builtin_mul_overflow(layout.size, count, &bytes)) gc::reject("managed allocation is too large", layout.name);
    bytes = std::max<size_t>(1, bytes);
    sizeClass = bytes > sizeClasses.back() ? sizeClassCount : classesBySize[(bytes - 1) / 16];
}

PreciseHeap::Request PreciseHeap::Request::atomic(size_t bytes) {
    static constexpr LyraGcLayout atomic{1, 0, nullptr, "atomic", LYRA_GC_LAYOUT_OBJECT, nullptr};
    return {atomic, bytes};
}

void* PreciseHeap::Cache::take(const Request& request) {
    if (request.sizeClass == sizeClassCount) return nullptr;
    auto& batch = batches[request.sizeClass];
    if (!batch.unused) return nullptr;
    auto index = batch.word * wordSlots + std::countr_zero(batch.unused);
    batch.unused &= batch.unused - 1;
    return batch.span->initialize(index, request);
}

PreciseHeap::PreciseHeap(size_t markThreads) : state(std::make_unique<State>()) {
    if (markThreads > 1) state->parallel = std::make_unique<State::ParallelMark>(*state, markThreads);
}
PreciseHeap::~PreciseHeap() = default;

void* PreciseHeap::allocate(const LyraGcLayout& layout, size_t count) { return allocate({layout, count}, nullptr, 0).object; }

PreciseHeap::Allocation PreciseHeap::allocate(const Request& request, Cache* cache, size_t batchBytes) {
    auto& span = request.sizeClass == sizeClassCount ? state->addSpan(sizeClassCount, request.bytes) : state->availableSpan(request.sizeClass);
    auto block = span.freeWord;
    auto& word = span.words[block];
    auto free = span.valid(block) & ~word.used;
    auto offset = std::countr_zero(free);
    auto width = std::clamp(cache && !span.dedicated() ? batchBytes / span.stride : 1, size_t{1}, wordSlots);
    auto slots = free & (lowBits(width) << offset);
    auto count = static_cast<size_t>(std::popcount(slots));
    word.used |= slots;
    span.used += count;
    if (!span.dedicated() && span.used == span.slots.size()) state->removeAvailable(span);
    while (span.freeWord < span.words.size() && span.words[span.freeWord].used == span.valid(span.freeWord)) ++span.freeWord;
    if (!request.tenured()) {
        word.young |= slots;
        span.young += count;
        if (!span.listedYoung) {
            span.listedYoung = true;
            state->nursery.push_back(&span);
        }
    }
    if (cache && !span.dedicated()) cache->batches[request.sizeClass] = {&span, block, slots & (slots - 1)};
    auto index = block * wordSlots + offset;
    auto* object = span.initialize(index, request);
    if (request.tenured() && traces(request.layout)) state->remember({&span, index}, true);
    return {object, count * span.stride};
}

size_t PreciseHeap::release(Cache& cache) {
    size_t returned = 0;
    for (auto& batch : cache.batches) {
        if (!batch.unused) continue;
        auto& span = *batch.span;
        auto& word = span.words[batch.word];
        if (span.used == span.slots.size()) state->makeAvailable(span);
        auto count = static_cast<size_t>(std::popcount(batch.unused));
        span.used -= count;
        span.young -= count;
        span.freeWord = std::min(span.freeWord, batch.word);
        word.used &= ~batch.unused;
        word.young &= ~batch.unused;
        returned += count * span.stride;
        batch = {};
    }
    return returned;
}

void PreciseHeap::describeStatic(const void* object, const LyraGcLayout& layout) { state->statics.insert_or_assign(object, &layout); }

bool PreciseHeap::isYoungPage(uintptr_t page) const {
    auto* span = state->pages.find(page);
    return span && !span->dedicated() && !span->hasOld;
}

void PreciseHeap::writeBarrier(const void* address) {
    auto object = state->find(address);
    if (object.span && !object.young() && !(object.word().remembered & object.bit()) && traces(object.layout()) &&
        reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(object.address()) < object.span->payload(object.index))
        state->remember(object, true);
}

void PreciseHeap::finalizeUnordered(void* object, LyraGcFinalizer call) {
    auto slot = state->base(object, "finalizer registration");
    if (state->finalizing.contains(object)) gc::reject("cannot register a pending finalizer", slot.layout().name);
    if (call) state->finalizers.insert_or_assign(object, call);
    else state->finalizers.erase(object);
}

void PreciseHeap::finishFinalizer(void* object) {
    if (!state->finalizing.erase(object)) gc::reject("no pending finalizer", "heap");
}

PreciseHeap::Cycle PreciseHeap::collect(Collection kind, std::span<const void* const> roots, bool verifyYoung, bool profile) {
    bool onlyYoung = kind == Collection::Young;
    Cycle cycle;
    auto finalizers = [&](const auto& mark) {
        std::erase_if(state->finalizers, [&](const auto& entry) {
            const auto& [object, call] = entry;
            auto slot = state->base(object, "finalizer registration");
            if ((onlyYoung && !slot.young()) || (slot.word().marked & slot.bit())) return false;
            cycle.finalizers.push_back({object, call});
            state->finalizing.insert(object);
            mark(object);
            return true;
        });
    };
    if (!onlyYoung && state->parallel) {
        auto& mark = *state->parallel;
        state->clearRemembered();
        mark.roots(roots);
        mark.drain();
        finalizers([&](const void* root) { mark.push(mark.jobs.front(), root, "new finalizer"); });
        mark.drain();
    } else {
        State::Marking mark{*state, onlyYoung};
        mark.roots(roots);
        if (onlyYoung) mark.scanRemembered();
        mark.drain();
        finalizers([&](const void* root) { mark.push(root, "new finalizer"); });
        mark.drain();
    }
    if (onlyYoung && verifyYoung) {
        State::Marking verify{*state, false, true};
        verify.roots(roots);
        verify.drain();
        for (auto* word : state->checked) word->checked = 0;
        state->checked.clear();
    }

    if (onlyYoung) for (auto* span : state->nursery) state->sweep(*span, true, profile, cycle);
    else for (auto& span : state->spans) state->sweep(*span, false, profile, cycle);
    std::erase_if(state->nursery, [](Span* span) { return !(span->listedYoung = span->young != 0); });
    std::erase_if(state->remembered, [](Span* span) { return !(span->listedRemembered = span->rememberedWords != 0); });
    for (auto* span : state->empty) {
        if (onlyYoung && !span->dedicated() && !state->spares[span->bucket]) state->spares[span->bucket] = span;
        else state->discard(*span);
    }
    state->empty.clear();
    return cycle;
}

size_t PreciseHeap::reservedBytes() const { return state->reserved; }
size_t PreciseHeap::spanBytes() const { return state->footprint + state->pages.bytes(); }

}
