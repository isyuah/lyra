#include "precise_heap.h"
#include "gc_trace.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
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
constexpr size_t cardBytes = PreciseHeap::cardBytes;
static_assert(spanSize == wordSlots * cardBytes && PreciseHeap::pageBytes % cardBytes == 0);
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

constexpr LyraGcLayout atomicLayout{1, 0, nullptr, "atomic", LYRA_GC_LAYOUT_OBJECT, nullptr};

}

namespace gc {

struct Span {
    struct Word { uint64_t used{}, young{}, aged{}, marked{}, checked{}, pending{}; };
    struct Cards {
        std::atomic<uint64_t> bits{};
        Cards* next{};
        Span* span{};
        size_t offset{};
    };

    std::byte* memory;
    size_t bytes, stride, slotCount;
    uint32_t bucket, reciprocal;
    size_t position{}, availableIndex = SIZE_MAX, freeWord{}, used{}, young{}, wideCount{};
    uint32_t pendingWords{};
    bool listedYoung{}, hasOld{};
    size_t cardBlockCount;
    Cards firstCards;
    std::unique_ptr<Cards[]> extraCards;
    std::unique_ptr<const LyraGcLayout*[]> layouts;
    std::unique_ptr<uint16_t[]> counts;
    std::vector<Word> words;

    Span(size_t bytes, size_t stride, size_t bucket, bool hasOld, bool hasReferences)
        : memory(static_cast<std::byte*>(::operator new(bytes, spanAlignment, std::nothrow))),
          bytes(bytes), stride(stride), slotCount(bytes / stride), bucket(static_cast<uint32_t>(bucket)),
          reciprocal(bucket == sizeClasses.size() ? 0 : strideReciprocals[bucket]),
          hasOld(hasOld), cardBlockCount(hasReferences ? 1 + (bytes - 1) / spanSize : 0), firstCards{0, nullptr, this, 0},
          extraCards(cardBlockCount > 1 ? std::make_unique<Cards[]>(cardBlockCount - 1) : nullptr),
          layouts(std::make_unique_for_overwrite<const LyraGcLayout*[]>(slotCount)),
          counts(dedicated() ? nullptr : std::make_unique_for_overwrite<uint16_t[]>(slotCount)),
          words((slotCount + wordSlots - 1) / wordSlots) {
        if (!memory) reject("managed allocation failed", "heap");
        for (size_t index = 1; index < cardBlockCount; ++index) {
            auto& block = cards(index);
            block.span = this;
            block.offset = index * spanSize;
        }
    }

    ~Span() { ::operator delete(memory, spanAlignment); }
    bool dedicated() const { return bucket == sizeClasses.size(); }
    uintptr_t base() const { return reinterpret_cast<uintptr_t>(memory); }
    size_t indexOf(size_t offset) const { return (static_cast<uint64_t>(offset) * reciprocal) >> strideShift; }
    Cards& cards(size_t index) { return index ? extraCards[index - 1] : firstCards; }
    void* address(size_t index) const { return memory + index * stride; }
    size_t count(size_t index) const { return dedicated() ? wideCount : counts[index]; }
    size_t payload(size_t index) const { return std::max<size_t>(1, layouts[index]->size * count(index)); }
    size_t footprint() const {
        return bytes + sizeof(Span) + (cardBlockCount > 1 ? (cardBlockCount - 1) * sizeof(Cards) : 0) +
            slotCount * sizeof(const LyraGcLayout*) + (dedicated() ? 0 : slotCount * sizeof(uint16_t)) + words.size() * sizeof(Word);
    }
    uint64_t valid(size_t block) const { return lowBits(std::min(wordSlots, slotCount - block * wordSlots)); }

    template<bool cached = false>
    void* initialize(size_t index, const PreciseHeap::Request& request) {
        layouts[index] = &request.layout;
        if (!cached && dedicated()) wideCount = request.count;
        else counts[index] = request.layout.size ? static_cast<uint16_t>(request.count) : 0;
        auto* object = address(index);
        if (&request.layout != &atomicLayout) {
            if (request.sizeClass == 0) std::memset(object, 0, sizeClasses.front());
            else std::memset(object, 0, request.bytes);
        }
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
    const LyraGcLayout& layout() const { return *span->layouts[index]; }
    void* address() const { return span->address(index); }
};

}

struct PreciseHeap::State {
    struct CardScan { Span::Cards* block; uint64_t bits; };
    std::vector<std::unique_ptr<Span>> spans;
    std::array<std::vector<Span*>, sizeClassCount> available;
    std::array<Span*, sizeClassCount> spares{};
    PageIndex pages;
    std::unordered_map<const void*, const LyraGcLayout*> statics;
    std::unordered_map<void*, LyraGcFinalizer> finalizers;
    std::unordered_set<void*> finalizing;
    std::vector<Span*> nursery, work, empty;
    std::atomic<Span::Cards*> dirtyCards{};
    std::vector<CardScan> cardsToScan;
    std::vector<Span::Word*> checked;
    size_t reserved{}, occupied{}, footprint{};

    static Object findInSpan(uintptr_t raw, Span* span) {
        if (!span) return {};
        auto index = span->indexOf(raw - span->base());
        if (index >= span->slotCount) return {};
        Object object{span, index};
        return object.word().used & object.bit() ? object : Object{};
    }

    Object find(const void* address) const {
        auto raw = reinterpret_cast<uintptr_t>(address);
        return findInSpan(raw, pages.find(raw / pageBytes));
    }

    Object find(const void* address, Span*& recent) const {
        auto raw = reinterpret_cast<uintptr_t>(address);
        if (!recent || raw - recent->base() >= recent->bytes) recent = pages.find(raw / pageBytes);
        return findInSpan(raw, recent);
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

    Span& addSpan(size_t bucket, size_t size, bool tenured = false, bool hasReferences = true) {
        bool dedicated = bucket == sizeClasses.size();
        if (size > SIZE_MAX - (pageBytes - 1)) gc::reject("managed allocation is too large", "heap");
        auto bytes = dedicated ? ((size + pageBytes - 1) / pageBytes) * pageBytes : spanSize;
        auto& span = *spans.emplace_back(std::make_unique<Span>(bytes, dedicated ? bytes : sizeClasses[bucket], bucket,
            tenured, hasReferences));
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

    void dirty(Span::Cards& block, uint64_t bits) {
        if ((block.bits.load(std::memory_order_relaxed) & bits) == bits) return;
        // The first writer links the block. It cannot park until the link is published.
        if (block.bits.fetch_or(bits, std::memory_order_relaxed)) return;
        auto* head = dirtyCards.load(std::memory_order_relaxed);
        do { block.next = head; }
        while (!dirtyCards.compare_exchange_weak(head, &block, std::memory_order_release, std::memory_order_relaxed));
    }

    void dirtyRange(Span& span, size_t begin, size_t bytes) {
        auto first = begin / cardBytes;
        auto last = (begin + bytes - 1) / cardBytes;
        auto block = first / wordSlots;
        if (block == last / wordSlots) {
            dirty(span.cards(block), lowBits(last - first + 1) << (first % wordSlots));
            return;
        }
        dirty(span.cards(block), UINT64_MAX << (first % wordSlots));
        while (++block < last / wordSlots) dirty(span.cards(block), UINT64_MAX);
        dirty(span.cards(block), lowBits(last % wordSlots + 1));
    }

    void remember(Span& span, const void* slot) {
        dirtyRange(span, reinterpret_cast<uintptr_t>(slot) - span.base(), sizeof(void*));
    }

    size_t takeCards(bool onlyYoung) {
        cardsToScan.clear();
        size_t count = 0;
        auto* block = dirtyCards.exchange(nullptr, std::memory_order_acquire);
        while (block) {
            auto bits = block->bits.exchange(0, std::memory_order_relaxed);
            if (onlyYoung) {
                cardsToScan.push_back({block, bits});
                count += std::popcount(bits);
            }
            block = block->next;
        }
        return count;
    }

    void scanCards(const CardScan& entry, const auto& visit) {
        auto& span = *entry.block->span;
        auto bits = entry.bits;
        uint64_t retained = 0;
        while (bits) {
            auto firstCard = std::countr_zero(bits);
            auto count = std::countr_one(bits >> firstCard);
            bits &= ~(lowBits(count) << firstCard);
            auto begin = entry.block->offset + firstCard * cardBytes;
            auto end = std::min(span.bytes, begin + count * cardBytes);
            auto first = span.indexOf(begin);
            auto last = std::min(span.indexOf(end - 1) + 1, span.slotCount);
            for (auto block = first / wordSlots; first < last; ++block) {
                auto upper = std::min(last, (block + 1) * wordSlots);
                auto range = lowBits(upper - first) << (first % wordSlots);
                auto& word = span.words[block];
                eachBit(word.used & ~word.young & range, [&](size_t offset, uint64_t) {
                    auto index = block * wordSlots + offset;
                    auto base = index * span.stride;
                    auto trace = [&](const void* slot, const char* name) {
                        if (!visit(gc::loadReference(slot), name)) return;
                        auto offset = reinterpret_cast<uintptr_t>(slot) - span.base();
                        // Keep the card that found the reference, including one that shares a slot with its neighbor.
                        auto card = (std::max(offset, begin) - entry.block->offset) / cardBytes;
                        retained |= uint64_t{1} << card;
                    };
                    if (begin <= base && span.stride <= end - base)
                        gc::traceSlots(span.address(index), span.layouts[index], span.count(index), trace);
                    else gc::traceSlotsInRange(span.address(index), span.layouts[index], span.count(index),
                        begin > base ? begin - base : 0, end - base, trace);
                });
                first = upper;
            }
        }
        if (retained) dirty(*entry.block, retained);
    }

    struct Marking {
        State& heap;
        bool onlyYoung, verify = false;
        Span* scanning{}, *recent{};

        bool push(const void* address, const char* from) {
            if (!address) return false;
            auto object = heap.find(address, recent);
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

        void scan(const void* address, const LyraGcLayout& layout, size_t count, Span* remember = nullptr) {
            gc::traceSlots(address, &layout, count, [&](const void* slot, const char* name) {
                if (push(gc::loadReference(slot), name) && remember) heap.remember(*remember, slot);
            });
        }

        void scan(Object object, bool remember) {
            scan(object.address(), object.layout(), object.span->count(object.index), remember ? object.span : nullptr);
        }

        void roots(std::span<const void* const> roots) {
            for (auto* root : roots) push(root, "heap root");
            for (auto* object : heap.finalizing) push(object, "pending finalizer");
            for (const auto& [address, layout] : heap.statics) if (traces(*layout)) scan(address, *layout, 1);
        }

        void scanRemembered() {
            for (const auto& entry : heap.cardsToScan)
                heap.scanCards(entry, [&](const void* child, const char* name) { return push(child, name); });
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
                        scan(object, !verify && (onlyYoung ? (word.aged & bit) != 0 : !object.young()));
                    });
                }
            }
            scanning = nullptr;
        }
    };

    struct ParallelMark {
        struct Job {
            std::vector<Object> work, next;
            Span* recent{};
        };

        enum class Work { Cards, Graph };

        State& heap;
        std::vector<Job> jobs;
        std::vector<std::thread> helpers;
        std::atomic<size_t> cursor{};
        std::mutex mutex;
        std::condition_variable workReady, workDone;
        size_t phase{}, finished{};
        Work work = Work::Graph;
        bool onlyYoung{}, stopping{};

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
                    run(jobs[worker]);
                    lock.lock();
                    if (++finished == helpers.size()) workDone.notify_one();
                }
            });
        }

        bool push(Job& job, const void* address, const char* from) {
            if (!address) return false;
            auto object = heap.find(address, job.recent);
            if (!object.span) {
                if (std::as_const(heap.statics).contains(address)) return false;
                gc::reject("unregistered object layout", from);
            }
            if (object.address() != address) gc::reject("unregistered object layout", from);
            const auto bit = object.bit();
            const auto& word = object.word();
            const bool young = word.young & bit;
            if (onlyYoung && !young) return false;
            auto marked = std::atomic_ref(object.word().marked);
            if (!(marked.load(std::memory_order_relaxed) & bit) && !(marked.fetch_or(bit, std::memory_order_relaxed) & bit) &&
                traces(object.layout())) job.next.push_back(object);
            return young && (!onlyYoung || !(word.aged & bit));
        }

        void roots(std::span<const void* const> roots) {
            auto& main = jobs.front();
            for (auto* root : roots) push(main, root, "heap root");
            for (auto* object : heap.finalizing) push(main, object, "pending finalizer");
            for (const auto& [address, layout] : heap.statics) if (traces(*layout))
                gc::traceObject(address, layout, 1, [&](const void* child, const char* from) { push(main, child, from); });
        }

        void scanGraph(Job& job) {
            constexpr size_t batch = 32;
            while (true) {
                size_t begin = cursor.fetch_add(batch, std::memory_order_relaxed);
                size_t remaining = batch;
                for (const auto& source : jobs) {
                    if (begin >= source.work.size()) { begin -= source.work.size(); continue; }
                    auto count = std::min(remaining, source.work.size() - begin);
                    for (const auto& object : std::span(source.work).subspan(begin, count)) {
                        bool remember = onlyYoung ? (object.word().aged & object.bit()) != 0 : !object.young();
                        gc::traceSlots(object.address(), &object.layout(), object.span->count(object.index),
                            [&](const void* slot, const char* name) {
                                if (push(job, gc::loadReference(slot), name) && remember) heap.remember(*object.span, slot);
                            });
                    }
                    remaining -= count;
                    if (!remaining) break;
                    begin = 0;
                }
                if (remaining == batch) return;
            }
        }

        void run(Job& job) {
            if (work == Work::Graph) { scanGraph(job); return; }
            constexpr size_t batch = 4;
            for (;;) {
                auto first = cursor.fetch_add(batch, std::memory_order_relaxed);
                if (first >= heap.cardsToScan.size()) return;
                auto last = std::min(first + batch, heap.cardsToScan.size());
                for (auto index = first; index < last; ++index)
                    heap.scanCards(heap.cardsToScan[index], [&](const void* child, const char* name) { return push(job, child, name); });
            }
        }

        void dispatch(Work task, bool split) {
            work = task;
            cursor.store(0, std::memory_order_relaxed);
            if (!split) { run(jobs.front()); return; }
            start();
            {
                std::lock_guard lock(mutex);
                finished = 0;
                ++phase;
            }
            workReady.notify_all();
            run(jobs.front());
            std::unique_lock lock(mutex);
            workDone.wait(lock, [&] { return finished == helpers.size(); });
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
                dispatch(Work::Graph, ready >= 512);
            }
        }
    };

    std::unique_ptr<ParallelMark> parallel;

    void sweep(Span& span, bool onlyYoung, bool profile, Cycle& cycle) {
        bool wasFull = span.used == span.slotCount;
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
                const auto released = std::popcount(dead);
                occupied -= released * span.stride;
                span.used -= released;
                span.freeWord = std::min(span.freeWord, block);
                word.used &= ~dead;
            }
            word.young = liveYoung & ~promoted;
            word.aged = onlyYoung ? word.young : word.aged & liveYoung;
            word.marked = 0;
        }
        if (wasFull && span.used != span.slotCount && !span.dedicated()) makeAvailable(span);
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

PreciseHeap::Request PreciseHeap::Request::atomic(size_t bytes) { return {atomicLayout, bytes}; }

void* PreciseHeap::Cache::take(const Request& request) {
    if (request.sizeClass == sizeClassCount) return nullptr;
    auto& batch = batches[request.sizeClass];
    if (!batch.unused) return nullptr;
    auto index = batch.word * wordSlots + std::countr_zero(batch.unused);
    batch.unused &= batch.unused - 1;
    return batch.span->initialize<true>(index, request);
}

void* PreciseHeap::Cache::takeSingle(const LyraGcLayout& layout) { return take({layout, 1}); }

PreciseHeap::PreciseHeap(size_t markThreads) : state(std::make_unique<State>()) {
    if (markThreads > 1) state->parallel = std::make_unique<State::ParallelMark>(*state, markThreads);
}
PreciseHeap::~PreciseHeap() = default;

void* PreciseHeap::allocate(const LyraGcLayout& layout, size_t count) { return allocate({layout, count}, nullptr, 0).object; }

PreciseHeap::Allocation PreciseHeap::allocate(const Request& request, Cache* cache, size_t batchBytes) {
    auto& span = request.sizeClass == sizeClassCount ?
        state->addSpan(sizeClassCount, request.bytes, request.tenured(), traces(request.layout)) : state->availableSpan(request.sizeClass);
    auto block = span.freeWord;
    auto& word = span.words[block];
    auto free = span.valid(block) & ~word.used;
    auto offset = std::countr_zero(free);
    auto width = std::clamp(cache && !span.dedicated() ? batchBytes / span.stride : 1, size_t{1}, wordSlots);
    auto slots = free & (lowBits(width) << offset);
    auto count = static_cast<size_t>(std::popcount(slots));
    word.used |= slots;
    span.used += count;
    if (!span.dedicated() && span.used == span.slotCount) state->removeAvailable(span);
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
    if (request.tenured() && span.cardBlockCount) state->dirtyRange(span, 0, request.bytes);
    const auto charged = count * span.stride;
    state->occupied += charged;
    return {object, charged};
}

size_t PreciseHeap::release(Cache& cache) {
    size_t returned = 0;
    for (auto& batch : cache.batches) {
        if (!batch.unused) continue;
        auto& span = *batch.span;
        auto& word = span.words[batch.word];
        if (span.used == span.slotCount) state->makeAvailable(span);
        auto count = static_cast<size_t>(std::popcount(batch.unused));
        span.used -= count;
        span.young -= count;
        span.freeWord = std::min(span.freeWord, batch.word);
        word.used &= ~batch.unused;
        word.young &= ~batch.unused;
        returned += count * span.stride;
        batch = {};
    }
    state->occupied -= returned;
    return returned;
}

void PreciseHeap::describeStatic(const void* object, const LyraGcLayout& layout) { state->statics.insert_or_assign(object, &layout); }

gc::Span* PreciseHeap::writeSpan(uintptr_t address, WriteCache* cache) const {
    auto page = address / pageBytes;
    if (cache) {
        auto& entry = cache->pages[page % cache->pages.size()];
        if (entry.number == page + 1) return entry.span;
        auto* span = state->pages.find(page);
        // Only a page already in the heap has stable ownership and generation until collection.
        if (!span) return nullptr;
        entry = {page + 1, span->hasOld && span->cardBlockCount ? span : nullptr};
        return entry.span;
    }
    auto* span = state->pages.find(page);
    return span && span->hasOld && span->cardBlockCount ? span : nullptr;
}

void PreciseHeap::writeBarrier(const void* address, WriteCache* cache) {
    writeRange(address, sizeof(void*), cache);
}

void PreciseHeap::writeRange(const void* address, size_t bytes, WriteCache* cache) {
    if (!bytes) return;
    auto raw = reinterpret_cast<uintptr_t>(address);
    // Mutators clear their caches before the collector consumes the dirty cards.
    if (cache && cache->covers(raw, bytes)) return;
    if (auto* span = writeSpan(raw, cache)) {
        state->dirtyRange(*span, raw - span->base(), bytes);
        if (cache) cache->remember(raw, bytes);
    }
}

void PreciseHeap::writeObject(const void* object, WriteCache* cache) {
    auto raw = reinterpret_cast<uintptr_t>(object);
    if (auto* span = writeSpan(raw, cache)) {
        auto offset = raw - span->base();
        state->dirtyRange(*span, offset, span->payload(span->indexOf(offset)));
    }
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
    auto dirtyCount = state->takeCards(onlyYoung);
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
    auto scanRemembered = [&](const auto& scan) {
        if (!dirtyCount) return;
        const auto start = std::chrono::steady_clock::now();
        scan();
        cycle.rememberedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    };
    bool splitCards = dirtyCount >= 512 && state->cardsToScan.size() >= 8;
    if (state->parallel && (!onlyYoung || splitCards || roots.size() >= 512)) {
        auto& mark = *state->parallel;
        mark.onlyYoung = onlyYoung;
        for (auto& job : mark.jobs) job.recent = nullptr;
        mark.roots(roots);
        scanRemembered([&] { mark.dispatch(State::ParallelMark::Work::Cards, splitCards); });
        mark.drain();
        finalizers([&](const void* root) { mark.push(mark.jobs.front(), root, "new finalizer"); });
        mark.drain();
    } else {
        State::Marking mark{*state, onlyYoung};
        mark.roots(roots);
        scanRemembered([&] { mark.scanRemembered(); });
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
    for (auto* span : state->empty) {
        if (onlyYoung && !span->dedicated() && !state->spares[span->bucket]) state->spares[span->bucket] = span;
        else state->discard(*span);
    }
    state->empty.clear();
    return cycle;
}

size_t PreciseHeap::reservedBytes() const { return state->reserved; }
size_t PreciseHeap::availableBytes() const { return state->reserved - state->occupied; }
size_t PreciseHeap::spanBytes() const { return state->footprint + state->pages.bytes(); }

}
