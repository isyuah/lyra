#include "byte_buffer.h"
#include "json_detail.h"
#include "managed.h"
#include "strings.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <jansson.h>
#include <limits>
#include <new>
#include <string>

namespace {
using namespace lyraRuntime;
using namespace lyraRuntime::json;

struct Fragment {
    char* data;
    std::size_t size{};
};

std::string_view floatFragment(double number, int precision, char* output) {
    auto* value = json_real(number);
    if (!value) std::abort();
    Fragment fragment{output};
    const auto write = [](const char* bytes, std::size_t size, void* context) {
        auto& fragment = *static_cast<Fragment*>(context);
        if (size > 32 - fragment.size) return -1;
        std::memcpy(fragment.data + fragment.size, bytes, size);
        fragment.size += size;
        return 0;
    };
    const auto status = json_dump_callback(value, write, &fragment, JSON_ENCODE_ANY | JSON_COMPACT | JSON_REAL_PRECISION(precision));
    json_decref(value);
    if (status < 0) std::abort();
    return {output, fragment.size};
}

template<class Float>
const void* floatText(Float number) {
    char buffer[32];
    auto text = floatFragment(number, std::numeric_limits<Float>::max_digits10, buffer);
    return lyraStringFromBytes(text.data(), text.size());
}

template<class Float>
const Node* floatNode(Float number) {
    char buffer[32];
    return numberNode(floatFragment(number, std::numeric_limits<Float>::max_digits10, buffer), false);
}

bool needsEscape(unsigned char byte) { return byte < 32 || byte == '"' || byte == '\\'; }

std::string_view escaped(unsigned char byte, char* output) {
    switch (byte) {
    case '"': return "\\\"";
    case '\\': return "\\\\";
    case '\b': return "\\b";
    case '\f': return "\\f";
    case '\n': return "\\n";
    case '\r': return "\\r";
    case '\t': return "\\t";
    default:
        constexpr char hex[] = "0123456789ABCDEF";
        std::memcpy(output, "\\u00", 4);
        output[4] = hex[byte >> 4];
        output[5] = hex[byte & 15];
        return {output, 6};
    }
}

struct Quoted {
    std::string_view rest;
    bool active{};

    std::string_view start(std::string_view text) {
        active = true;
        rest = text;
        return "\"";
    }

    std::string_view next(char* output) {
        if (rest.empty()) { active = false; return "\""; }
        auto length = std::size_t{};
        while (length < rest.size() && !needsEscape(rest[length])) ++length;
        if (length) {
            const auto raw = rest.substr(0, length);
            rest.remove_prefix(length);
            return raw;
        }
        const auto escape = escaped(rest.front(), output);
        rest.remove_prefix(1);
        return escape;
    }
};

enum class Stage { Open, Member, Key, Colon, Child, Close };
enum class Status : std::int64_t { More, Done, Limit, Nesting, Busy };
struct Frame { const Node* value; std::size_t index; Stage stage; };

// Cursor frames and string fragments borrow immutable data from the traced root.
struct Encoder {
    const Node* root;
    bool pretty;
    std::size_t maximum, written{}, level{1};
    Status status{Status::More};
    std::array<Frame, maxDepth + 1> stack;
    std::array<char, 2 * (maxDepth + 1) + 2> scratch;
    Quoted quote;
    std::string_view pending;

    Encoder(const Node* value, bool pretty, std::size_t maximum)
        : root(value), pretty(pretty), maximum(maximum) {
        stack[0] = {root, 0, Stage::Open};
    }

    const char* error() const {
        switch (status) {
        case Status::Limit: return sizeError;
        case Status::Nesting: return nestingError;
        case Status::Busy: return bufferError;
        default: std::abort();
        }
    }

    std::string_view next() {
        if (quote.active) return quote.next(scratch.data());
        while (level) {
            auto& frame = stack[level - 1];
            const auto* value = frame.value;
            const auto object = value->kind == Kind::Object;
            switch (frame.stage) {
            case Stage::Open:
                if (!object && value->kind != Kind::Array) {
                    --level;
                    return scalar(value);
                }
                frame.stage = Stage::Member;
                return object ? "{" : "[";
            case Stage::Member:
                if (frame.index == value->size) {
                    frame.stage = Stage::Close;
                    if (value->size && pretty) return indent(level - 1, false);
                } else {
                    frame.stage = object ? Stage::Key : Stage::Child;
                    if (pretty) return indent(level, frame.index != 0);
                    if (frame.index) return ",";
                }
                break;
            case Stage::Key:
                frame.stage = Stage::Colon;
                return quote.start(textView(value->entries[frame.index].key));
            case Stage::Colon:
                frame.stage = Stage::Child;
                return pretty ? ": " : ":";
            case Stage::Child:
                if (level == stack.size()) { status = Status::Nesting; return {}; }
                frame.stage = Stage::Member;
                stack[level++] = {value->entries[frame.index++].value, 0, Stage::Open};
                break;
            case Stage::Close:
                --level;
                return object ? "}" : "]";
            }
        }
        status = Status::Done;
        return {};
    }

    std::size_t fill(char* destination, std::size_t size) {
        std::size_t count = 0;
        while (count < size && status == Status::More) {
            if (pending.empty()) pending = next();
            if (pending.empty()) break;
            if (written == maximum) { status = Status::Limit; break; }
            const auto copied = std::min({pending.size(), size - count, maximum - written});
            std::memcpy(destination + count, pending.data(), copied);
            pending.remove_prefix(copied);
            count += copied;
            written += copied;
        }
        return count;
    }

private:
    std::string_view indent(std::size_t depth, bool comma) {
        auto* end = scratch.data();
        if (comma) *end++ = ',';
        *end++ = '\n';
        std::memset(end, ' ', depth * 2);
        return {scratch.data(), end + depth * 2};
    }

    template<class Integer>
    std::string_view integer(Integer value) {
        const auto* end = std::to_chars(scratch.data(), scratch.data() + scratch.size(), value).ptr;
        return {scratch.data(), end};
    }

    std::string_view scalar(const Node* value) {
        switch (value->kind) {
        case Kind::Null: return "null";
        case Kind::Boolean: return value->number ? "true" : "false";
        case Kind::Integer: return integer(value->number);
        case Kind::Unsigned: return integer(value->unsignedNumber);
        case Kind::Decimal: case Kind::WideInteger: return textView(value->text);
        case Kind::Text: return quote.start(textView(value->text));
        default: std::abort();
        }
    }
};

}

extern "C" const void* lyraJsonFloat32Text(float value) { return floatText(value); }
extern "C" const void* lyraJsonFloat64Text(double value) { return floatText(value); }
extern "C" const Node* lyraJsonFloat32(float value) { return floatNode(value); }
extern "C" const Node* lyraJsonFloat(double value) { return floatNode(value); }

extern "C" const void* lyraJsonQuote(const void* text) {
    GcNativeRoots roots(text);
    Quoted quote;
    std::string output(quote.start(textView(text)));
    char escape[6];
    while (quote.active) output += quote.next(escape);
    return lyraStringFromBytes(output.data(), output.size());
}

extern "C" const Node* lyraJsonEncode(const Node* value, std::uint8_t pretty) {
    GcNativeRoots roots(value);
    Encoder encoder(value, pretty != 0, 0);
    std::string output;
    while (true) {
        auto fragment = encoder.next();
        if (fragment.empty()) break;
        output += fragment;
    }
    if (encoder.status != Status::Done) return invalid(encoder.error());
    return textNode(Kind::Text, lyraStringFromBytes(output.data(), output.size()));
}

extern "C" Encoder* lyraJsonEncoder(const Node* value, std::uint8_t pretty, std::int64_t maximum) {
    GcNativeRoots roots(value);
    return ::new (lyraGcAllocTyped<Encoder, offsetof(Encoder, root)>()) Encoder(value, pretty != 0, maximum);
}

extern "C" std::int64_t lyraJsonFill(Encoder* encoder, const LyraByteSlice* destination) {
    GcNativeRoots roots(encoder, destination);
    BufferLease lease(*destination, true);
    if (!lease) { encoder->status = Status::Busy; return 0; }
    return encoder->fill(lease.writableData(), destination->size);
}

extern "C" std::int64_t lyraJsonEncoderStatus(const Encoder* encoder) { return static_cast<std::int64_t>(encoder->status); }
extern "C" const void* lyraJsonEncoderError(const Encoder* encoder) {
    const auto* error = encoder->error();
    return lyraStringFromBytes(error, std::strlen(error));
}
