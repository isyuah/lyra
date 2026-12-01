#include "byte_buffer.h"
#include "cbor_detail.h"
#include "managed.h"
#include "strings.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace lyraRuntime;
using namespace lyraRuntime::cbor;

enum class Stage { Header, Data, Children, End };
enum class Status : std::int64_t { More, Done, Failed };

struct Key {
    std::size_t index;
    std::string bytes;
};

struct Frame {
    const Node* value;
    std::size_t index{};
    Stage stage{Stage::Header};
    std::vector<Key> keys;
};

std::optional<std::uint16_t> halfBits(double magnitude, std::uint16_t sign) {
    if (magnitude == 0) return sign;
    int exponent;
    const auto fraction = std::frexp(magnitude, &exponent);
    if (exponent < -23 || exponent > 16) return {};
    const auto subnormal = exponent < -13;
    const auto significand = subnormal ? std::ldexp(magnitude, 24) : std::ldexp(fraction, 11);
    const auto integral = static_cast<std::uint16_t>(significand);
    if (significand != integral) return {};
    if (subnormal) return sign | integral;
    return sign | ((exponent + 14) << 10) | (integral & 1023);
}

class Cursor {
public:
    Cursor(const Node* root, std::size_t maxBytes, std::size_t maxItems, unsigned maxDepth, bool deterministic)
        : maxBytes(maxBytes), maxItems(maxItems), maxDepth(maxDepth), deterministic(deterministic) {
        if (root->depth > maxDepth) fail(Error::Depth, "nesting limit exceeded");
        else stack.push_back({root, 0, Stage::Header, {}});
    }

    std::string_view take(std::size_t maximum) {
        if (status != Status::More) return {};
        if (pending.empty()) pending = next();
        if (pending.empty()) return {};
        if (written == maxBytes) { fail(Error::Limit, "byte limit exceeded"); return {}; }
        const auto size = std::min({maximum, maxBytes - written, pending.size()});
        const auto chunk = pending.substr(0, size);
        pending.remove_prefix(size);
        written += size;
        return chunk;
    }

    std::string collect() {
        std::string output;
        while (true) {
            const auto chunk = take(noOffset);
            if (chunk.empty()) return output;
            output.append(chunk);
        }
    }

    Status state() const { return status; }
    const Node* problem() const { return error(failureKind, failure, written); }
    void busy() { fail(Error::Busy, "output buffer range is busy"); }

private:
    const std::size_t maxBytes, maxItems;
    const unsigned maxDepth;
    const bool deterministic;
    // These frames borrow nodes transitively retained by the encoder's root.
    std::vector<Frame> stack;
    std::array<char, 9> buffer;
    std::string_view pending;
    std::size_t written{}, items{};
    Status status{Status::More};
    Error failureKind{};
    const char* failure{};

    bool fail(Error kind, const char* detail) {
        status = Status::Failed;
        failureKind = kind;
        failure = detail;
        return false;
    }

    std::string_view head(unsigned major, std::uint64_t argument, unsigned width) {
        const auto additional = width ? 24u + std::countr_zero(width) : static_cast<unsigned>(argument);
        buffer[0] = static_cast<char>(major << 5 | additional);
        for (unsigned i = width; i != 0; --i) {
            buffer[i] = static_cast<char>(argument & 255);
            argument >>= 8;
        }
        return {buffer.data(), width + 1};
    }

    std::string_view head(unsigned major, std::uint64_t argument) {
        const auto width = argument < 24 ? 0 : argument <= UINT8_MAX ? 1 : argument <= UINT16_MAX ? 2 : argument <= UINT32_MAX ? 4 : 8;
        return head(major, argument, width);
    }

    std::string_view number(std::uint64_t bits) {
        const auto sign = bits >> 63;
        const auto magnitude = bits & 0x7fff'ffff'ffff'ffff;
        constexpr std::uint64_t infinite = 0x7ff0'0000'0000'0000;
        if (magnitude >= infinite) {
            const auto payload = magnitude - infinite;
            if (payload % (1ULL << 42) == 0) return head(7, (sign << 15) | 0x7c00 | (payload >> 42), 2);
            if (payload % (1ULL << 29) == 0) return head(7, (sign << 31) | 0x7f80'0000 | (payload >> 29), 4);
        } else {
            const auto value = std::bit_cast<double>(bits);
            if (auto half = halfBits(std::abs(value), static_cast<std::uint16_t>(sign << 15))) return head(7, *half, 2);
            if (std::abs(value) <= std::numeric_limits<float>::max()) {
                const auto single = static_cast<float>(value);
                if (static_cast<double>(single) == value) return head(7, std::bit_cast<std::uint32_t>(single), 4);
            }
        }
        return head(7, bits, 8);
    }

    bool sortKeys(Frame& frame) {
        std::size_t keyBytes = 0;
        for (std::size_t i = 0; i < frame.value->size; i += 2) {
            Cursor key(frame.value->children[i], maxBytes - written - keyBytes, maxItems - items, maxDepth - stack.size(), true);
            auto bytes = key.collect();
            if (key.status != Status::Done) return fail(key.failureKind, key.failure);
            keyBytes += bytes.size();
            items += key.items;
            frame.keys.push_back({i, std::move(bytes)});
        }
        std::sort(frame.keys.begin(), frame.keys.end(), [](const Key& left, const Key& right) { return left.bytes.compare(right.bytes) < 0; });
        return true;
    }

    std::string_view initial(Frame& frame) {
        if (items == maxItems) { fail(Error::Limit, "item limit exceeded"); return {}; }
        ++items;
        const auto& value = *frame.value;
        frame.stage = Stage::End;
        switch (value.kind) {
        case Kind::Unsigned: return head(0, value.argument);
        case Kind::Negative: return head(1, value.argument);
        case Kind::Bytes: case Kind::Text:
            frame.stage = Stage::Data;
            return head(value.kind == Kind::Bytes ? 2 : 3, value.size);
        case Kind::Array:
            frame.stage = Stage::Children;
            return head(4, value.size);
        case Kind::Map:
            if (deterministic && !sortKeys(frame)) return {};
            frame.stage = Stage::Children;
            return head(5, value.size / 2);
        case Kind::Tag:
            frame.stage = Stage::Children;
            return head(6, value.argument);
        case Kind::Simple: return head(7, value.argument);
        case Kind::Float: return number(value.argument);
        default: std::abort();
        }
    }

    std::string_view next() {
        while (!stack.empty()) {
            auto& frame = stack.back();
            switch (frame.stage) {
            case Stage::Header: return initial(frame);
            case Stage::Data:
                frame.stage = Stage::End;
                if (frame.value->size) return dataView(frame.value->content);
                break;
            case Stage::Children: {
                if (frame.index == frame.value->size) { frame.stage = Stage::End; break; }
                auto index = frame.index++;
                if (deterministic && frame.value->kind == Kind::Map) {
                    auto& key = frame.keys[index / 2];
                    if (index % 2 == 0) return key.bytes;
                    std::string{}.swap(key.bytes);
                    index = key.index + 1;
                }
                const auto* child = frame.value->children[index];
                stack.push_back({child, 0, Stage::Header, {}});
                break;
            }
            case Stage::End: stack.pop_back(); break;
            }
        }
        status = Status::Done;
        return {};
    }
};

struct Encoder {
    const Node* root;
    Cursor cursor;
};

}

extern "C" const Node* lyraCborEncode(const Node* value, std::int64_t maxBytes, std::int64_t maxItems, std::int64_t maxDepth, std::uint8_t deterministic) {
    GcNativeRoots keep(value);
    Cursor cursor(value, maxBytes, maxItems, maxDepth, deterministic != 0);
    const auto output = cursor.collect();
    if (cursor.state() != Status::Done) return cursor.problem();
    return dataNode(Kind::Bytes, lyraStringFromBytes(output.data(), output.size()));
}

extern "C" Encoder* lyraCborEncoder(const Node* value, std::int64_t maxBytes, std::int64_t maxItems, std::int64_t maxDepth, std::uint8_t deterministic) {
    GcNativeRoots keep(value);
    auto* encoder = ::new (lyraGcAllocTyped<Encoder, offsetof(Encoder, root)>()) Encoder{value, Cursor(value, maxBytes, maxItems, maxDepth, deterministic != 0)};
    GcNativeRoots roots(encoder);
    lyraGcFinalizeUnordered(encoder, [](void* value, void*) { static_cast<Encoder*>(value)->~Encoder(); });
    return encoder;
}

extern "C" std::int64_t lyraCborFill(Encoder* encoder, const LyraByteSlice* target) {
    GcNativeRoots roots(encoder, target);
    BufferLease lease(*target, true);
    if (!lease) { encoder->cursor.busy(); return 0; }
    std::size_t count = 0;
    auto* output = lease.writableData();
    while (count < target->size) {
        const auto chunk = encoder->cursor.take(target->size - count);
        if (chunk.empty()) break;
        std::memcpy(output + count, chunk.data(), chunk.size());
        count += chunk.size();
    }
    return count;
}

extern "C" std::int64_t lyraCborEncoderState(const Encoder* encoder) { return static_cast<std::int64_t>(encoder->cursor.state()); }
extern "C" const Node* lyraCborEncoderError(const Encoder* encoder) { return encoder->cursor.problem(); }
