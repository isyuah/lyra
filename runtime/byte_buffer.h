#pragma once

#include <cstddef>

struct LyraByteBuffer;

struct LyraByteSlice {
    LyraByteBuffer* buffer;
    const void* bytes;
    std::size_t start, size;
};

namespace lyraRuntime {

class BufferLease {
public:
    BufferLease(const LyraByteSlice& slice, bool writing);
    ~BufferLease();
    BufferLease(const BufferLease&) = delete;
    BufferLease& operator=(const BufferLease&) = delete;

    explicit operator bool() const { return held; }
    const char* data() const { return address; }
    char* writableData() const;

private:
    LyraByteBuffer* buffer;
    BufferLease* next{};
    std::size_t start, end;
    const char* address{};
    bool writing, held{};
};

}
