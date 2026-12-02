#include "byte_buffer.h"
#include "cbor_detail.h"
#include "managed.h"
#include "strings.h"

#include <algorithm>
#include <cstring>
#include <lyra/utf8.hpp>
#include <new>
#include <string>
#include <unordered_set>
#include <vector>

namespace {
using namespace lyraRuntime;
using namespace lyraRuntime::cbor;

struct Frame {
    Node* value;
    std::size_t length, start, capacity;
};

class Decoder {
public:
    static const Node* parse(const void* input, std::size_t maxBytes, std::size_t maxItems, unsigned maxDepth) {
        Decoder decoder(maxBytes, maxItems, maxDepth);
        GcNativeRoots roots(input, decoder.root, decoder.frames);
        return decoder.read(dataView(input), true);
    }

    static Decoder* create(std::size_t maxBytes, std::size_t maxItems, unsigned maxDepth) {
        auto* decoder = ::new (lyraGcAllocTyped<Decoder, offsetof(Decoder, root), offsetof(Decoder, frames)>())
            Decoder(maxBytes, maxItems, maxDepth);
        GcNativeRoots roots(decoder);
        lyraGcFinalizeUnordered(decoder, [](void* value, void*) { static_cast<Decoder*>(value)->~Decoder(); });
        return decoder;
    }

    const Node* read(std::string_view input, bool finish) {
        while (!input.empty()) {
            if (offset == maxBytes) return error(Error::Limit, "byte limit exceeded", offset);
            if (payloadLeft) {
                const auto take = std::min(payloadLeft, input.size());
                payload.append(input.data(), take);
                input.remove_prefix(take);
                offset += take;
                payloadLeft -= take;
                if (payloadLeft == 0 && !endChunk()) return problem();
                continue;
            }
            const auto byte = static_cast<std::uint8_t>(input.front());
            input.remove_prefix(1);
            ++offset;
            if (argumentLeft) {
                argument = (argument << 8) | byte;
                if (--argumentLeft == 0 && !handle(argument)) return problem();
            } else if (!head(byte)) return problem();
        }
        if (!finish) return nullptr;
        if (payloadLeft || argumentLeft || level || stringChunks || !root) return error(Error::Truncated, "incomplete data item", offset);
        return root;
    }

private:
    const Node* root{};
    Frame* frames{};
    // Map keys are retained by the traced aggregate during validation.
    std::vector<std::unordered_set<const Node*, KeyHash, KeyEqual>> keys;
    const std::size_t maxBytes, maxItems;
    const unsigned maxDepth;
    std::size_t offset{}, items{}, level{};
    std::size_t start{}, payloadLeft{}, stringStart{}, chunkOffset{}, chunkPayload{};
    unsigned major{}, additional{}, argumentLeft{}, stringMajor{};
    std::uint64_t argument{};
    bool stringChunks{};
    std::string payload;
    const char* failure{};
    Error failureKind{};
    std::size_t failureOffset{};

    Decoder(std::size_t maxBytes, std::size_t maxItems, unsigned maxDepth)
        : maxBytes(maxBytes), maxItems(maxItems), maxDepth(maxDepth) {}

    const Node* problem() const { return error(failureKind, failure, failureOffset); }

    bool fail(Error kind, const char* detail, std::size_t at) {
        failure = detail;
        failureKind = kind;
        failureOffset = at;
        return false;
    }

    bool malformed(const char* detail) { return fail(Error::Malformed, detail, start); }

    bool deliver(const Node* child, std::size_t at) {
        GcNativeRoots keep(child);
        while (level) {
            auto& frame = frames[level - 1];
            auto* parent = frame.value;
            if (parent->kind == Kind::Map && parent->size % 2 == 0 && !keys.back().insert(child).second) {
                return fail(Error::DuplicateKey, "duplicate map key", at);
            }
            if (parent->size == frame.capacity) {
                frame.capacity = std::min(frame.length, frame.capacity ? frame.capacity * 2 : 4);
                auto* children = allocateChildren(frame.capacity);
                if (parent->size) std::memcpy(children, parent->children, parent->size * sizeof(*children));
                gcWrite(parent);
                parent->children = children;
            }
            setChild(parent, parent->size++, child);
            if (parent->size < frame.length) return true;
            child = parent;
            at = frame.start;
            closeFrame();
        }
        gcWrite(this);
        root = child;
        return true;
    }

    void closeFrame() {
        keys.pop_back();
        frames[--level] = {};
    }

    bool open(Kind kind, std::uint64_t number, std::size_t length) {
        auto* value = node(kind, number);
        GcNativeRoots keep(value);
        if (!length) return deliver(value, start);
        if (!frames) {
            auto* storage = lyraGcAllocTyped<Frame, offsetof(Frame, value)>(maxDepth + 1);
            gcWrite(this);
            frames = storage;
        }
        gcWrite(frames + level);
        frames[level++] = {value, length, start, 0};
        keys.emplace_back();
        return true;
    }

    bool endString() {
        const auto kind = stringMajor == 2 ? Kind::Bytes : Kind::Text;
        auto* value = dataNode(kind, lyraStringFromBytes(payload.data(), payload.size()));
        payload.clear();
        stringChunks = false;
        return deliver(value, stringStart);
    }

    bool endChunk() {
        if (stringMajor == 3) {
            const auto bytes = std::string_view(payload).substr(chunkPayload);
            if (!lyraUtf8Valid(bytes.data(), bytes.size())) {
                for (std::size_t i = 0; i < bytes.size();) {
                    const auto width = lyra::utf8::sequenceWidth(static_cast<unsigned char>(bytes[i]));
                    if (width > bytes.size() - i || !lyraUtf8Valid(bytes.data() + i, width)) {
                        return fail(Error::InvalidUtf8, "invalid UTF-8 text", chunkOffset + i);
                    }
                    i += width;
                }
            }
        }
        return stringChunks || endString();
    }

    bool beginChunk(std::uint64_t length) {
        if (length > maxBytes - offset) return fail(Error::Limit, "string length exceeds the remaining byte limit", start);
        chunkOffset = offset;
        chunkPayload = payload.size();
        payloadLeft = static_cast<std::size_t>(length);
        return payloadLeft || endChunk();
    }

    bool breakItem() {
        if (stringChunks) return endString();
        if (!level || frames[level - 1].length != noOffset) return malformed("unexpected break byte");
        const auto& frame = frames[level - 1];
        const auto* value = frame.value;
        if (value->kind == Kind::Map && value->size % 2) return malformed("break in place of a map value");
        const auto at = frame.start;
        closeFrame();
        return deliver(value, at);
    }

    bool beginIndefinite() {
        switch (major) {
        case 2: case 3:
            stringChunks = true;
            stringStart = start;
            stringMajor = major;
            return true;
        case 4: return open(Kind::Array, 0, noOffset);
        case 5: return open(Kind::Map, 0, noOffset);
        default: return malformed("indefinite length is invalid for this type");
        }
    }

    bool handle(std::uint64_t value) {
        if (stringChunks) return beginChunk(value);
        switch (major) {
        case 0: return deliver(node(Kind::Unsigned, value), start);
        case 1: return deliver(node(Kind::Negative, value), start);
        case 2: case 3:
            stringStart = start;
            stringMajor = major;
            return beginChunk(value);
        case 4: case 5: {
            const auto stride = major == 4 ? 1 : 2;
            if (value > (maxItems - items) / stride || value > (maxBytes - offset) / stride) {
                return fail(Error::Limit, "container length exceeds the remaining item or byte limit", start);
            }
            return open(major == 4 ? Kind::Array : Kind::Map, 0, static_cast<std::size_t>(value) * stride);
        }
        case 6: return open(Kind::Tag, value, 1);
        default:
            if (additional >= 25) return deliver(node(Kind::Float, decodeFloat(value, 1u << (additional - 24))), start);
            if (additional == 24 && value < 32) return malformed("invalid two-byte simple value");
            return deliver(node(Kind::Simple, value), start);
        }
    }

    bool head(std::uint8_t byte) {
        start = offset - 1;
        if (root) return malformed("trailing bytes after the root data item");
        if (byte == 0xff) return breakItem();
        major = byte >> 5;
        additional = byte & 31;
        if (stringChunks) {
            if (major != stringMajor || additional == 31) return malformed("expected a definite string chunk of the same type");
        } else {
            if (level > maxDepth) return fail(Error::Depth, "nesting limit exceeded", start);
            if (items == maxItems) return fail(Error::Limit, "item limit exceeded", start);
            ++items;
        }
        if (additional < 24) return handle(additional);
        if (additional < 28) {
            argument = 0;
            argumentLeft = 1u << (additional - 24);
            return true;
        }
        if (additional == 31) return beginIndefinite();
        return malformed("reserved additional information");
    }
};
}

extern "C" const Node* lyraCborParse(const void* input, std::int64_t maxBytes, std::int64_t maxItems, std::int64_t maxDepth) {
    return Decoder::parse(input, maxBytes, maxItems, maxDepth);
}

extern "C" Decoder* lyraCborDecoder(std::int64_t maxBytes, std::int64_t maxItems, std::int64_t maxDepth) {
    return Decoder::create(maxBytes, maxItems, maxDepth);
}

extern "C" const Node* lyraCborFeed(Decoder* decoder, const LyraByteSlice* source, std::uint8_t finish) {
    GcNativeRoots roots(decoder, source);
    BufferLease lease(*source, false);
    if (!lease) return error(Error::Busy, "input buffer range is busy");
    return decoder->read({lease.data(), source->size}, finish != 0);
}
