#include "byte_buffer.h"
#include "managed.h"
#include "strings.h"

#include <atomic>
#include <bit>
#include <cstdint>
#include <new>
#include <string_view>
#include <uv.h>

namespace {

using lyraRuntime::BufferLease;
struct Random {
    std::atomic<uint64_t> state;
    uint64_t next() {
        uint64_t value = state.fetch_add(UINT64_C(0x9e3779b97f4a7c15), std::memory_order_relaxed) + UINT64_C(0x9e3779b97f4a7c15);
        value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
        value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
        return value ^ (value >> 31);
    }
};

}

extern "C" Random* lyraRandomCreate(uint64_t seed) {
    return ::new (lyraGcAllocAtomic(sizeof(Random))) Random{seed};
}

extern "C" uint64_t lyraRandomNext(Random* source) { return source->next(); }

extern "C" uint64_t lyraRandomBelow(Random* source, uint64_t limit) {
    const auto threshold = (0 - limit) % limit;
    for (;;) {
        auto value = source->next();
        if (value >= threshold) return value % limit;
    }
}

extern "C" int64_t lyraRandomIntRange(Random* source, int64_t minimum, int64_t maximum) {
    const auto lo = static_cast<std::uint64_t>(minimum);
    const auto span = static_cast<std::uint64_t>(maximum) - lo;
    return std::bit_cast<std::int64_t>(lo + lyraRandomBelow(source, span));
}

extern "C" double lyraRandomFloat64(Random* source) {
    return static_cast<double>(source->next() >> 11) * 0x1.0p-53;
}

extern "C" int64_t lyraRandomFill(Random* source, const LyraByteSlice* view) {
    BufferLease lease(*view, true);
    if (!lease) return UV_EBUSY;
    auto* out = lease.writableData();
    for (std::size_t index = 0; index < view->size;) {
        auto value = source->next();
        for (unsigned byte = 0; byte < 8 && index < view->size; ++byte, ++index) {
            out[index] = static_cast<char>(value & 255);
            value >>= 8;
        }
    }
    return 0;
}

extern "C" int64_t lyraSecureRandomFill(const LyraByteSlice* view) {
    lyraRuntime::GcNativeRoots roots(view);
    BufferLease lease(*view, true);
    if (!lease) return UV_EBUSY;
    lyraRuntime::GcBlocking blocked;
    return uv_random(nullptr, nullptr, lease.writableData(), view->size, 0, nullptr);
}

extern "C" const void* lyraRandomError(int64_t status) {
    std::string_view message{uv_strerror(static_cast<int>(status))};
    return lyraStringFromBytes(message.data(), message.size());
}
