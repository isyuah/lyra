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
    // Requires an active mutator so collection cannot unlink the page during lookup.
    bool isYoungPage(uintptr_t page) const;
    void writeBarrier(const void* address);
    void finalizeUnordered(void* object, LyraGcFinalizer call);
    void finishFinalizer(void* object);
    Cycle collect(Collection kind, std::span<const void* const> roots, bool verifyYoung = false, bool profile = true);
    size_t reservedBytes() const;
    size_t spanBytes() const;

private:
    struct State;
    std::unique_ptr<State> state;
};

}
