#include "byte_buffer.h"
#include "locks.h"
#include "managed.h"
#include "strings.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

struct LyraByteBuffer {
    uv_mutex_t mutex;
    lyraRuntime::BufferLease* leases;

    char* data() { return reinterpret_cast<char*>(this) + sizeof(*this); }
};

namespace lyraRuntime {

BufferLease::BufferLease(const LyraByteSlice& slice, bool writing)
    : buffer(slice.buffer), start(slice.start), end(slice.start + slice.size), writing(writing) {
    if (!buffer) {
        if (writing) std::abort();
        address = lyraStringBytes(slice.bytes) + start;
        held = true;
        return;
    }
    // The list contains only active borrows. The caller keeps the slice rooted
    // until this object is destroyed, including across native I/O callbacks.
    Lock lock(buffer->mutex);
    if (start != end) {
        for (auto* lease = buffer->leases; lease; lease = lease->next)
            if ((writing || lease->writing) && start < lease->end && lease->start < end) return;
        next = buffer->leases;
        buffer->leases = this;
    }
    address = buffer->data() + start;
    held = true;
}

BufferLease::~BufferLease() {
    if (!buffer || !held || start == end) return;
    Lock lock(buffer->mutex);
    auto** link = &buffer->leases;
    while (*link != this) link = &(*link)->next;
    *link = next;
}

char* BufferLease::writableData() const {
    if (!held || !writing) std::abort();
    return const_cast<char*>(address);
}

}

extern "C" LyraByteBuffer* lyraByteBufferCreate(int64_t capacity) {
    auto* buffer = ::new (lyraGcAllocAtomic(sizeof(LyraByteBuffer) + static_cast<std::size_t>(capacity))) LyraByteBuffer{};
    lyraRuntime::GcNativeRoots roots(buffer);
    lyraRuntime::initMutex(buffer->mutex);
    std::memset(buffer->data(), 0, static_cast<std::size_t>(capacity));
    lyraGcFinalizeUnordered(buffer, [](void* object, void*) {
        uv_mutex_destroy(&static_cast<LyraByteBuffer*>(object)->mutex);
    });
    return buffer;
}

static LyraByteSlice* view(LyraByteBuffer* buffer, const void* bytes, std::size_t start, std::size_t size) {
    lyraRuntime::GcNativeRoots roots(buffer, bytes);
    auto* storage = lyraGcAllocTyped<LyraByteSlice, offsetof(LyraByteSlice, buffer), offsetof(LyraByteSlice, bytes)>();
    return ::new (storage) LyraByteSlice{buffer, bytes, start, size};
}

extern "C" LyraByteSlice* lyraByteBufferView(LyraByteBuffer* buffer, int64_t start, int64_t size) {
    return view(buffer, nullptr, static_cast<std::size_t>(start), static_cast<std::size_t>(size));
}

extern "C" LyraByteSlice* lyraBytesReadView(const void* bytes) {
    return view(nullptr, bytes, 0, lyraStringLength(bytes));
}

extern "C" LyraByteSlice* lyraByteSlicePart(const LyraByteSlice* slice, int64_t start, int64_t size) {
    return view(slice->buffer, slice->bytes, slice->start + static_cast<std::size_t>(start), static_cast<std::size_t>(size));
}
