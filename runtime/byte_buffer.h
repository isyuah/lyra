#pragma once

#include <atomic>
#include <cstddef>

struct LyraByteBuffer;
struct LyraByteBorrow;

struct LyraByteSlice {
    LyraByteBuffer* buffer;
    const void* bytes;
    std::size_t start, size;
    LyraByteBorrow* borrow{};
};

namespace lyraRuntime {

class BufferLease {
public:
    BufferLease(const LyraByteSlice& slice, bool writing);
    ~BufferLease();
    BufferLease(const BufferLease&) = delete;
    BufferLease& operator=(const BufferLease&) = delete;

    explicit operator bool() const { return held.load(std::memory_order_acquire); }
    const char* data() const { return address; }
    char* writableData() const;
    void release();

private:
    LyraByteBuffer* buffer;
    BufferLease* next{};
    std::size_t start, end;
    const char* address{};
    bool writing;
    std::atomic<bool> held{};
};

}
