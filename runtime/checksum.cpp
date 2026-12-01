#include "byte_buffer.h"
#include "locks.h"
#include "managed.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <new>

namespace {

enum class Algorithm { Crc32, Crc32C, Crc64, Adler32, XxHash64 };

template<class Value, Value Polynomial, bool Reflected = true>
consteval std::array<Value, 256> crcTable() {
    std::array<Value, 256> result{};
    constexpr auto top = sizeof(Value) * 8 - 1;
    for (unsigned index = 0; index < result.size(); ++index) {
        auto value = Reflected ? static_cast<Value>(index) : static_cast<Value>(index) << (top - 7);
        for (unsigned bit = 0; bit < 8; ++bit) {
            if constexpr (Reflected) value = (value >> 1) ^ ((value & 1) ? Polynomial : 0);
            else value = (value << 1) ^ ((value >> top) ? Polynomial : 0);
        }
        result[index] = value;
    }
    return result;
}

constexpr auto crc32 = crcTable<std::uint32_t, 0xedb88320>();
constexpr auto crc32c = crcTable<std::uint32_t, 0x82f63b78>();
constexpr auto crc64 = crcTable<std::uint64_t, UINT64_C(0x42f0e1eba9ea3693), false>();

constexpr std::uint64_t prime1 = UINT64_C(11400714785074694791);
constexpr std::uint64_t prime2 = UINT64_C(14029467366897019727);
constexpr std::uint64_t prime3 = UINT64_C(1609587929392839161);
constexpr std::uint64_t prime4 = UINT64_C(9650029242287828579);
constexpr std::uint64_t prime5 = UINT64_C(2870177450012600261);

template<class Word> Word little(const char* data) {
    Word word;
    std::memcpy(&word, data, sizeof(word));
    if constexpr (std::endian::native == std::endian::big) {
        if constexpr (sizeof(Word) == sizeof(std::uint32_t)) return __builtin_bswap32(word);
        else return __builtin_bswap64(word);
    }
    return word;
}

std::uint64_t round(std::uint64_t acc, std::uint64_t value) {
    return std::rotl(acc + value * prime2, 31) * prime1;
}

struct XxHash {
    std::array<std::uint64_t, 4> lanes{prime1 + prime2, prime2, 0, 0 - prime1};
    std::array<char, 32> tail{};
    std::uint64_t length{};
    std::size_t buffered{};
    bool hadStripe{};

    void stripe(const char* data) {
        for (std::size_t lane = 0; lane < lanes.size(); ++lane)
            lanes[lane] = round(lanes[lane], little<std::uint64_t>(data + 8 * lane));
        hadStripe = true;
    }

    void update(const char* data, std::size_t size) {
        if (!size) return;
        length += size;
        if (buffered) {
            const auto used = std::min(tail.size() - buffered, size);
            std::memcpy(tail.data() + buffered, data, used);
            buffered += used;
            if (buffered < tail.size()) return;
            stripe(tail.data());
            buffered = 0;
            data += used;
            size -= used;
        }
        while (size >= tail.size()) {
            stripe(data);
            data += tail.size();
            size -= tail.size();
        }
        std::memcpy(tail.data(), data, size);
        buffered = size;
    }

    std::uint64_t digest() const {
        auto value = prime5;
        if (hadStripe) {
            value = std::rotl(lanes[0], 1) + std::rotl(lanes[1], 7) + std::rotl(lanes[2], 12) + std::rotl(lanes[3], 18);
            for (const auto lane : lanes) value = (value ^ round(0, lane)) * prime1 + prime4;
        }
        value += length;
        std::size_t offset = 0;
        while (buffered - offset >= 8) {
            value = std::rotl(value ^ round(0, little<std::uint64_t>(tail.data() + offset)), 27) * prime1 + prime4;
            offset += 8;
        }
        if (buffered - offset >= 4) {
            value = std::rotl(value ^ (little<std::uint32_t>(tail.data() + offset) * prime1), 23) * prime2 + prime3;
            offset += 4;
        }
        for (; offset < buffered; ++offset)
            value = std::rotl(value ^ (static_cast<unsigned char>(tail[offset]) * prime5), 11) * prime1;
        value = (value ^ (value >> 33)) * prime2;
        value = (value ^ (value >> 29)) * prime3;
        return value ^ (value >> 32);
    }
};

struct Checksum {
    uv_mutex_t mutex{};
    Algorithm algorithm;
    std::uint64_t state{};
    XxHash xx{};

    void reset() {
        switch (algorithm) {
            case Algorithm::Crc32: case Algorithm::Crc32C: state = UINT32_MAX; break;
            case Algorithm::Crc64: state = 0; break;
            case Algorithm::Adler32: state = 1; break;
            case Algorithm::XxHash64: xx = {}; break;
        }
    }

    void update(const char* data, std::size_t size) {
        if (algorithm == Algorithm::XxHash64) {
            xx.update(data, size);
            return;
        }
        if (algorithm == Algorithm::Adler32) {
            constexpr std::uint32_t prime = 65521;
            auto a = static_cast<std::uint32_t>(state & 65535);
            auto b = static_cast<std::uint32_t>(state >> 16);
            for (std::size_t index = 0; index < size; ++index) {
                a = (a + static_cast<unsigned char>(data[index])) % prime;
                b = (a + b) % prime;
            }
            state = (b << 16) | a;
            return;
        }
        if (algorithm == Algorithm::Crc64) {
            for (std::size_t index = 0; index < size; ++index)
                state = (state << 8) ^ crc64[static_cast<unsigned char>((state >> 56) ^ data[index])];
            return;
        }
        const auto& table = algorithm == Algorithm::Crc32 ? crc32 : crc32c;
        for (std::size_t index = 0; index < size; ++index)
            state = (state >> 8) ^ table[static_cast<unsigned char>(state ^ data[index])];
    }

    std::uint64_t digest() const {
        switch (algorithm) {
            case Algorithm::Crc32: case Algorithm::Crc32C: return state ^ UINT32_MAX;
            case Algorithm::XxHash64: return xx.digest();
            default: return state;
        }
    }
};

}

extern "C" Checksum* lyraChecksumCreate(int64_t algorithm) {
    auto* sum = ::new (lyraGcAllocAtomic(sizeof(Checksum))) Checksum{.algorithm = static_cast<Algorithm>(algorithm)};
    lyraRuntime::GcNativeRoots roots(sum);
    lyraRuntime::initMutex(sum->mutex);
    sum->reset();
    lyraGcFinalizeUnordered(sum, [](void* object, void*) { uv_mutex_destroy(&static_cast<Checksum*>(object)->mutex); });
    return sum;
}

extern "C" int64_t lyraChecksumUpdate(Checksum* sum, const LyraByteSlice* input) {
    lyraRuntime::BufferLease data(*input, false);
    if (!data) return 1;
    lyraRuntime::Lock lock(sum->mutex);
    sum->update(data.data(), input->size);
    return 0;
}

extern "C" void lyraChecksumReset(Checksum* sum) {
    lyraRuntime::Lock lock(sum->mutex);
    sum->reset();
}

extern "C" uint64_t lyraChecksumValue(Checksum* sum) {
    lyraRuntime::Lock lock(sum->mutex);
    return sum->digest();
}
