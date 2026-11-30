#include "byte_buffer.h"
#include "managed.h"
#include "strings.h"

#include <atomic>
#include <cstdint>
#include <new>
#include <string>
#include <string_view>
#include <uv.h>

namespace {

using lyraRuntime::BufferLease;
constexpr std::string_view base64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::string_view base64Url = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

struct Decoded {
    const void* bytes;
    int64_t invalid;
};

Decoded* decoded(const void* bytes, int64_t invalid = -1) {
    lyraRuntime::GcNativeRoots roots(bytes);
    return ::new (lyraGcAllocTyped<Decoded, offsetof(Decoded, bytes)>()) Decoded{bytes, invalid};
}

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

extern "C" const void* lyraBase64Encode(const void* bytes, uint8_t url, uint8_t padded) {
    auto alphabet = url ? base64Url : base64;
    auto* input = reinterpret_cast<const unsigned char*>(lyraStringBytes(bytes));
    auto size = lyraStringLength(bytes);
    std::string output;
    output.reserve(size / 3 * 4 + 4);
    uint32_t bits = 0;
    unsigned available = 0;
    for (std::size_t index = 0; index < size; ++index) {
        bits = (bits << 8) | input[index];
        available += 8;
        while (available >= 6) {
            available -= 6;
            output.push_back(alphabet[(bits >> available) & 63]);
        }
    }
    if (available) output.push_back(alphabet[(bits << (6 - available)) & 63]);
    if (padded && output.size() % 4) output.append(4 - output.size() % 4, '=');
    return lyraStringFromBytes(output.data(), output.size());
}

extern "C" Decoded* lyraBase64Decode(const void* text, uint8_t url, uint8_t padded) {
    auto alphabet = url ? base64Url : base64;
    std::string_view input{lyraStringBytes(text), lyraStringLength(text)};
    auto digits = input.find('=');
    if (digits == input.npos) digits = input.size();
    std::string output;
    output.reserve(digits / 4 * 3 + 2);
    uint32_t bits = 0;
    unsigned available = 0;
    for (std::size_t index = 0; index < digits; ++index) {
        auto value = alphabet.find(input[index]);
        if (value == alphabet.npos) return decoded(nullptr, index);
        bits = (bits << 6) | static_cast<uint32_t>(value);
        available += 6;
        if (available >= 8) {
            available -= 8;
            output.push_back(static_cast<char>((bits >> available) & 255));
        }
    }
    const auto padding = (4 - digits % 4) % 4;
    if (padding == 3) return decoded(nullptr, digits - 1);
    if (bits & ((1u << available) - 1)) return decoded(nullptr, digits - 1);
    if (input.size() - digits != (padded ? padding : 0)) return decoded(nullptr, digits);
    if (auto bad = input.find_first_not_of('=', digits); bad != input.npos) return decoded(nullptr, bad);
    return decoded(lyraStringFromBytes(output.data(), output.size()));
}

extern "C" const void* lyraBase64Value(const Decoded* result) { return result->bytes; }
extern "C" int64_t lyraBase64Invalid(const Decoded* result) { return result->invalid; }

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
