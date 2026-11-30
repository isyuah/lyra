#include "precise_heap.h"
#include "gc_trace.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <list>
#include <new>
#include <unordered_map>
#include <unordered_set>

namespace lyraRuntime {
namespace {

constexpr size_t pageBytes = 32 * 1024;
constexpr size_t granularity = 4 * 1024;
constexpr auto pageAlignment = std::align_val_t(granularity);
constexpr std::array<size_t, 32> sizeClasses{
    16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512,
    640, 768, 896, 1024, 1280, 1536, 1792, 2048, 2560, 3072, 3584, 4096, 5120, 6144, 7168, 8192
};
constexpr uint8_t old = 2;
constexpr uint8_t liveBit = 1, verifyBit = 2;

struct Page;
using Pages = std::list<std::unique_ptr<Page>>;

struct Slot {
    Page* page;
    const LyraGcLayout* layout{};
    LyraGcFinalizer finalizer{};
    uint16_t inlineCount{};
    uint8_t age{}, mark{};
    bool remembered{};

    void* address() const;
    size_t count() const;
    size_t size() const { return std::max<size_t>(1, layout->size * count()); }
};

struct Page {
    std::byte* memory;
    size_t bytes, stride, bucket;
    size_t occupied{}, virgin{}, wideCount{};
    std::vector<Slot> slots;
    std::vector<size_t> recycled;
    Pages::iterator owner;
    std::list<Page*>::iterator writable;

    Page(size_t bytes, size_t stride, size_t bucket)
        : memory(static_cast<std::byte*>(::operator new(bytes, pageAlignment, std::nothrow))),
          bytes(bytes), stride(stride), bucket(bucket), slots(bytes / stride) {
        if (!memory) gc::reject("managed allocation failed", "heap");
        for (auto& slot : slots) slot.page = this;
    }

    ~Page() { ::operator delete(memory, pageAlignment); }
    bool large() const { return bucket == sizeClasses.size(); }
    bool full() const { return occupied == slots.size(); }
    uintptr_t base() const { return reinterpret_cast<uintptr_t>(memory); }
};

void* Slot::address() const { return page->memory + (this - page->slots.data()) * page->stride; }
size_t Slot::count() const { return page->large() ? page->wideCount : inlineCount; }

uintptr_t pageOf(uintptr_t address) { return address & ~(static_cast<uintptr_t>(granularity) - 1); }

}

struct PreciseHeap::State {
    Pages pages;
    std::array<std::list<Page*>, sizeClasses.size()> available;
    std::unordered_map<uintptr_t, Page*> ownership;
    std::unordered_map<const void*, const LyraGcLayout*> statics;
    std::vector<Slot*> young, tenured, remembered;
    std::unordered_set<Slot*> finalizing;
    size_t reserved{};

    Slot* containing(const void* address) const {
        auto raw = reinterpret_cast<uintptr_t>(address);
        auto found = ownership.find(pageOf(raw));
        if (found == ownership.end()) return nullptr;
        auto& page = *found->second;
        auto offset = raw - page.base();
        auto index = offset / page.stride;
        if (index >= page.slots.size()) return nullptr;
        auto& slot = page.slots[index];
        return slot.layout && offset % page.stride < slot.size() ? &slot : nullptr;
    }

    Slot& base(const void* object, const char* from) const {
        auto* slot = containing(object);
        if (!slot || slot->address() != object) gc::reject("unregistered object layout", from);
        return *slot;
    }

    void makeAvailable(Page& page) {
        auto& list = available[page.bucket];
        page.writable = list.insert(list.begin(), &page);
    }

    Page& addPage(size_t bucket, size_t size) {
        bool large = bucket == sizeClasses.size();
        if (size > SIZE_MAX - (granularity - 1)) gc::reject("managed allocation is too large", "heap");
        auto bytes = large ? ((size + granularity - 1) / granularity) * granularity : pageBytes;
        auto position = pages.insert(pages.end(), std::make_unique<Page>(bytes, large ? bytes : sizeClasses[bucket], bucket));
        auto& page = **position;
        page.owner = position;
        for (size_t offset = 0; offset < bytes; offset += granularity) ownership.emplace(page.base() + offset, &page);
        reserved += bytes;
        if (!large) makeAvailable(page);
        return page;
    }

    Slot& reserve(size_t size) {
        auto bucket = static_cast<size_t>(std::ranges::lower_bound(sizeClasses, size) - sizeClasses.begin());
        auto& page = bucket == sizeClasses.size() || available[bucket].empty() ? addPage(bucket, size) : *available[bucket].front();
        size_t index;
        if (page.recycled.empty()) index = page.virgin++;
        else { index = page.recycled.back(); page.recycled.pop_back(); }
        ++page.occupied;
        if (!page.large() && page.full()) available[bucket].erase(page.writable);
        return page.slots[index];
    }

    void remember(Slot& slot) {
        if (!slot.remembered && (slot.layout->referenceCount || slot.layout->kind == LYRA_GC_LAYOUT_FRAME)) {
            slot.remembered = true;
            remembered.push_back(&slot);
        }
    }

    void release(Slot& slot, std::vector<Page*>& empty) {
        auto& page = *slot.page;
        if (!page.large() && page.full()) makeAvailable(page);
        page.recycled.push_back(static_cast<size_t>(&slot - page.slots.data()));
        slot.layout = nullptr;
        if (--page.occupied == 0) empty.push_back(&page);
    }

    void discardPage(Page& page) {
        if (!page.large()) available[page.bucket].erase(page.writable);
        for (size_t offset = 0; offset < page.bytes; offset += granularity) ownership.erase(page.base() + offset);
        reserved -= page.bytes;
        pages.erase(page.owner);
    }

    struct Marking {
        State& heap;
        uint8_t bit;
        bool onlyYoung;
        std::vector<Slot*> pending{};
        size_t cursor{};

        void push(const void* address, const char* from) {
            if (!address || heap.statics.contains(address)) return;
            auto& slot = heap.base(address, from);
            if ((onlyYoung && slot.age == old) || (slot.mark & bit)) return;
            slot.mark |= bit;
            pending.push_back(&slot);
        }

        void scan(const void* object, const LyraGcLayout* layout, size_t count) {
            gc::traceObject(object, layout, count, [&](const void* child, const char* from) { push(child, from); });
        }

        void scan(const Slot& slot) { scan(slot.address(), slot.layout, slot.count()); }

        void roots(std::span<const void* const> roots) {
            for (auto* root : roots) push(root, "heap root");
            for (auto* slot : heap.finalizing) push(slot->address(), "pending finalizer");
            for (const auto& [object, layout] : heap.statics) scan(object, layout, 1);
        }

        void drain() {
            while (cursor < pending.size()) scan(*pending[cursor++]);
        }
    };

    void checkYoung(std::span<const void* const> roots) {
        Marking verify{*this, verifyBit, false};
        verify.roots(roots);
        verify.drain();
        for (auto* slot : verify.pending) {
            if (slot->age != old && !(slot->mark & liveBit)) gc::reject("missing old-to-young write barrier", slot->layout->name);
            slot->mark &= ~verifyBit;
        }
    }

    void pruneRemembered() {
        std::erase_if(remembered, [&](Slot* slot) {
            bool stillYoung = false;
            if (slot->layout) gc::traceObject(slot->address(), slot->layout, slot->count(), [&](const void* address, const char* from) {
                if (address && !statics.contains(address)) stillYoung |= base(address, from).age != old;
            });
            slot->remembered = stillYoung;
            return !stillYoung;
        });
    }
};

PreciseHeap::PreciseHeap() : state(std::make_unique<State>()) {}
PreciseHeap::~PreciseHeap() = default;

void* PreciseHeap::allocate(const LyraGcLayout& layout, size_t count) {
    if (layout.kind == LYRA_GC_LAYOUT_OPAQUE) gc::reject("unsupported object layout", layout.name);
    if (layout.kind == LYRA_GC_LAYOUT_FRAME && count != 1) gc::reject("invalid async frame allocation", layout.name);
    if (layout.size && count > SIZE_MAX / layout.size) gc::reject("managed allocation is too large", layout.name);
    auto size = std::max<size_t>(1, layout.size * count);
    auto& slot = state->reserve(size);
    slot.layout = &layout;
    if (slot.page->large()) slot.page->wideCount = count;
    else slot.inlineCount = layout.size ? static_cast<uint16_t>(count) : 0;
    slot.finalizer = nullptr;
    slot.mark = 0;
    slot.age = size >= largeObjectBytes ? old : 0;
    slot.remembered = false;
    auto* object = slot.address();
    std::memset(object, 0, size);
    if (slot.age == old) {
        state->tenured.push_back(&slot);
        state->remember(slot);
    } else state->young.push_back(&slot);
    return object;
}

void* PreciseHeap::allocateAtomic(size_t bytes) {
    static constexpr LyraGcLayout atomic{1, 0, nullptr, "atomic", LYRA_GC_LAYOUT_OBJECT, nullptr};
    return allocate(atomic, bytes);
}

void PreciseHeap::describeStatic(const void* object, const LyraGcLayout& layout) {
    state->statics.insert_or_assign(object, &layout);
}

void PreciseHeap::writeBarrier(const void* address) {
    if (auto* slot = state->containing(address); slot && slot->age == old) state->remember(*slot);
}

void PreciseHeap::finishFrame(void* object) {
    auto* slot = state->containing(object);
    if (!slot || slot->layout->kind != LYRA_GC_LAYOUT_FRAME) return;
    auto pc = uint32_t{LYRA_GC_FRAME_CLEANUP};
    std::memcpy(object, &pc, sizeof(pc));
    if (slot->age == old) state->remember(*slot);
}

void PreciseHeap::finalizeUnordered(void* object, LyraGcFinalizer call) {
    auto& slot = state->base(object, "finalizer registration");
    if (state->finalizing.contains(&slot)) gc::reject("cannot register a pending finalizer", slot.layout->name);
    slot.finalizer = call;
}

void PreciseHeap::finishFinalizer(void* object) {
    if (!state->finalizing.erase(&state->base(object, "finalizer completion")))
        gc::reject("no pending finalizer", "heap");
}

PreciseHeap::Cycle PreciseHeap::collect(Collection kind, std::span<const void* const> roots, bool verifyYoung) {
    bool onlyYoung = kind == Collection::Young;
    State::Marking mark{*state, liveBit, onlyYoung};
    mark.roots(roots);
    if (onlyYoung) for (auto* slot : state->remembered) mark.scan(*slot);
    mark.drain();

    Cycle cycle;
    auto queue = [&](const std::vector<Slot*>& candidates) {
        for (auto* slot : candidates) if (!(slot->mark & liveBit) && slot->finalizer) {
            cycle.finalizers.push_back({slot->address(), slot->finalizer});
            state->finalizing.insert(slot);
            slot->finalizer = nullptr;
            mark.push(slot->address(), "new finalizer");
        }
    };
    if (!onlyYoung) queue(state->tenured);
    queue(state->young);
    mark.drain();
    if (onlyYoung && verifyYoung) state->checkYoung(roots);

    std::vector<Page*> empty;
    auto sweep = [&](std::vector<Slot*>& candidates, bool nursery) {
        std::erase_if(candidates, [&](Slot* slot) {
            if (!(slot->mark & liveBit)) {
                cycle.reclaimedBytes += slot->size();
                state->release(*slot, empty);
                return true;
            }
            slot->mark = 0;
            if (nursery) cycle.youngSurvivorBytes += slot->size();
            if (onlyYoung && ++slot->age == old) {
                cycle.promotedBytes += slot->size();
                state->tenured.push_back(slot);
                state->remember(*slot);
                return true;
            }
            return false;
        });
    };
    if (!onlyYoung) sweep(state->tenured, false);
    sweep(state->young, true);
    state->pruneRemembered();
    for (auto* page : empty) state->discardPage(*page);
    return cycle;
}

size_t PreciseHeap::reservedBytes() const { return state->reserved; }

}
