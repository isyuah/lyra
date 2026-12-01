#include "byte_buffer.h"
#include "locks.h"
#include "managed.h"
#include "strings.h"
#include <lyra/string.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

struct LyraByteBuffer {
    uv_mutex_t mutex;
    lyraRuntime::BufferLease* leases;

    char* data() { return reinterpret_cast<char*>(this) + sizeof(*this); }
};

struct LyraByteBorrow {
    LyraByteSlice view;
    LyraByteBorrow* parent;
    lyraRuntime::BufferLease lease;

    LyraByteBorrow(const LyraByteSlice& slice, bool writing)
        : view{slice.buffer, slice.bytes, slice.start, slice.size, this}, parent(slice.borrow), lease(slice, writing) {}
};

namespace lyraRuntime {

BufferLease::BufferLease(const LyraByteSlice& slice, bool writing)
    : buffer(slice.buffer), start(slice.start), end(slice.start + slice.size), writing(writing) {
    if (!buffer) {
        if (writing) std::abort();
        for (auto* parent = slice.borrow; parent; parent = parent->parent)
            if (!parent->lease) return;
        address = lyraStringBytes(slice.bytes) + start;
        held.store(true, std::memory_order_release);
        return;
    }
    // The list contains only active borrows. The caller keeps the slice rooted
    // until this object is destroyed, including across native I/O callbacks.
    Lock lock(buffer->mutex);
    for (auto* parent = slice.borrow; parent; parent = parent->parent)
        if (!parent->lease || (writing && !parent->lease.writing)) return;
    if (start != end) {
        for (auto* lease = buffer->leases; lease; lease = lease->next) {
            if ((!writing && !lease->writing) || start >= lease->end || lease->start >= end) continue;
            // A derived view may use a reservation held by its ancestors. It
            // still competes with other operations on the same reserved range.
            auto* parent = slice.borrow;
            while (parent && &parent->lease != lease) parent = parent->parent;
            if (!parent) return;
        }
        next = buffer->leases;
        buffer->leases = this;
    }
    address = buffer->data() + start;
    held.store(true, std::memory_order_release);
}

BufferLease::~BufferLease() { release(); }

void BufferLease::release() {
    if (!buffer || start == end) {
        held.store(false, std::memory_order_release);
        return;
    }
    Lock lock(buffer->mutex);
    if (!held.exchange(false, std::memory_order_acq_rel)) return;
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

static LyraByteSlice* view(LyraByteBuffer* buffer, const void* bytes, std::size_t start, std::size_t size, LyraByteBorrow* borrow = nullptr) {
    lyraRuntime::GcNativeRoots roots(buffer, bytes, borrow);
    auto* storage = lyraGcAllocTyped<LyraByteSlice, offsetof(LyraByteSlice, buffer), offsetof(LyraByteSlice, bytes), offsetof(LyraByteSlice, borrow)>();
    return ::new (storage) LyraByteSlice{buffer, bytes, start, size, borrow};
}

extern "C" LyraByteSlice* lyraByteBufferView(LyraByteBuffer* buffer, int64_t start, int64_t size) {
    return view(buffer, nullptr, static_cast<std::size_t>(start), static_cast<std::size_t>(size));
}

extern "C" LyraByteSlice* lyraBytesReadView(const void* bytes) {
    return view(nullptr, bytes, 0, lyraStringLength(bytes));
}

extern "C" LyraByteSlice* lyraByteSlicePart(const LyraByteSlice* slice, int64_t start, int64_t size) {
    return view(slice->buffer, slice->bytes, slice->start + static_cast<std::size_t>(start), static_cast<std::size_t>(size), slice->borrow);
}

extern "C" LyraByteSlice* lyraByteBorrowStart(const LyraByteSlice* slice, uint8_t writing) {
    lyraRuntime::GcNativeRoots roots(slice);
    constexpr auto viewOffset = offsetof(LyraByteBorrow, view);
    static_assert(viewOffset == 0);
    auto* storage = lyraGcAllocTyped<LyraByteBorrow, viewOffset + offsetof(LyraByteSlice, buffer),
        viewOffset + offsetof(LyraByteSlice, bytes), offsetof(LyraByteBorrow, parent)>();
    auto* borrow = ::new (storage) LyraByteBorrow(*slice, writing != 0);
    return borrow->lease ? &borrow->view : nullptr;
}

extern "C" void lyraByteBorrowEnd(LyraByteBorrow* borrow) { borrow->lease.release(); }

extern "C" const LyraByteSlice* lyraByteNativeRange(const LyraByteSlice* view) { return view; }

extern "C" unsigned char lyraByteWithRead(const LyraByteSlice* slice, LyraReadByteRange use, void* context) {
    lyraRuntime::GcNativeRoots roots(slice);
    lyraRuntime::BufferLease lease(*slice, false);
    if (!lease) return 0;
    use(reinterpret_cast<const unsigned char*>(lease.data()), slice->size, context);
    return 1;
}

extern "C" unsigned char lyraByteWithWrite(const LyraByteSlice* slice, LyraWriteByteRange use, void* context) {
    if (!slice->buffer) return 0;
    lyraRuntime::GcNativeRoots roots(slice);
    lyraRuntime::BufferLease lease(*slice, true);
    if (!lease) return 0;
    use(reinterpret_cast<unsigned char*>(lease.writableData()), slice->size, context);
    return 1;
}
