#pragma once

#include "managed.h"

#include <memory>
#include <span>
#include <vector>

namespace lyraRuntime {

class PreciseHeap {
public:
    static constexpr size_t largeObjectBytes = 64 * 1024;

    enum class Collection { Young, Full };

    struct Finalizer {
        void* object;
        LyraGcFinalizer call;
    };

    struct Cycle {
        size_t reclaimedBytes{}, promotedBytes{}, youngSurvivorBytes{};
        std::vector<Finalizer> finalizers;
    };

    PreciseHeap();
    ~PreciseHeap();
    PreciseHeap(const PreciseHeap&) = delete;
    PreciseHeap& operator=(const PreciseHeap&) = delete;

    void* allocate(const LyraGcLayout& layout, size_t count = 1);
    void* allocateAtomic(size_t bytes);
    void describeStatic(const void* object, const LyraGcLayout& layout);
    void writeBarrier(const void* address);
    void finishFrame(void* object);
    void finalizeUnordered(void* object, LyraGcFinalizer call);
    void finishFinalizer(void* object);
    Cycle collect(Collection kind, std::span<const void* const> roots, bool verifyYoung = false);
    size_t reservedBytes() const;

private:
    struct State;
    std::unique_ptr<State> state;
};

}
