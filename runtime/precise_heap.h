#pragma once

#include "managed.h"

#include <array>
#include <memory>
#include <span>
#include <vector>

namespace lyraRuntime {

namespace gc { struct Span; }

class PreciseHeap {
    static constexpr size_t sizeClassCount = 32;

public:
    static constexpr size_t pageBytes = 4 * 1024;
    static constexpr size_t cardBytes = 512;
    static constexpr size_t largeObjectBytes = 64 * 1024;

    enum class Collection { Young, Full };

    struct Request {
        const LyraGcLayout& layout;
        size_t count, bytes, sizeClass;

        Request(const LyraGcLayout& layout, size_t count);
        static Request atomic(size_t bytes);
        bool tenured() const { return bytes >= largeObjectBytes; }
    };

    class Cache {
        friend class PreciseHeap;
        struct Batch {
            gc::Span* span{};
            size_t word{};
            uint64_t unused{};
        };
        std::array<Batch, sizeClassCount> batches{};
    public:
        Cache() = default;
        Cache(const Cache&) = delete;
        Cache& operator=(const Cache&) = delete;
        void* take(const Request& request);
        void* takeSingle(const LyraGcLayout& layout);
    };

    class WriteCache {
        friend class PreciseHeap;
        struct Page { uintptr_t number{}; gc::Span* span{}; };
        std::array<Page, 64> pages{};
        uintptr_t dirtyStart{};
        size_t dirtyBytes{};

        bool covers(uintptr_t address, size_t bytes) const {
            auto offset = address - dirtyStart;
            return offset < dirtyBytes && bytes <= dirtyBytes - offset;
        }

        void remember(uintptr_t address, size_t bytes) {
            dirtyStart = address / cardBytes * cardBytes;
            dirtyBytes = ((address + bytes - 1) / cardBytes + 1) * cardBytes - dirtyStart;
        }
    public:
        void clear() { pages.fill({}); dirtyBytes = 0; }
    };

    struct Allocation {
        void* object;
        size_t chargedBytes;
    };

    struct Finalizer {
        void* object;
        LyraGcFinalizer call;
    };

    struct Cycle {
        size_t reclaimedBytes{}, promotedBytes{}, promotedCharge{}, youngSurvivorCharge{}, oldLiveCharge{};
        uint64_t rememberedNs{};
        std::vector<Finalizer> finalizers;
    };

    explicit PreciseHeap(size_t markThreads = 1);
    ~PreciseHeap();
    PreciseHeap(const PreciseHeap&) = delete;
    PreciseHeap& operator=(const PreciseHeap&) = delete;

    void* allocate(const LyraGcLayout& layout, size_t count = 1);
    Allocation allocate(const Request& request, Cache* cache, size_t batchBytes);
    size_t release(Cache& cache);
    void describeStatic(const void* object, const LyraGcLayout& layout);
    // Active mutators can record writes concurrently. Clear their caches before sweeping.
    void writeBarrier(const void* address, WriteCache* cache = nullptr);
    void writeRange(const void* address, size_t bytes, WriteCache* cache = nullptr);
    void writeObject(const void* object, WriteCache* cache = nullptr);
    void finalizeUnordered(void* object, LyraGcFinalizer call);
    void finishFinalizer(void* object);
    Cycle collect(Collection kind, std::span<const void* const> roots, bool verifyYoung = false, bool profile = true);
    size_t reservedBytes() const;
    size_t availableBytes() const;
    size_t spanBytes() const;

private:
    gc::Span* writeSpan(uintptr_t address, WriteCache* cache) const;
    struct State;
    std::unique_ptr<State> state;
};

}
