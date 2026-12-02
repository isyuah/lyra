#include "byte_buffer.h"
#include "json_detail.h"
#include "managed.h"
#include "strings.h"

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <jansson.h>
#include <lyra/utf8.hpp>
#include <new>
#include <string>
#include <unordered_set>
#include <vector>

namespace {
using namespace lyraRuntime;
using namespace lyraRuntime::json;

enum class Position { First, Key, Colon, Value, Next };
enum class Token { Structure, String, Number, Literal };
enum class StringPart { Text, Escape, Hex, PairSlash, PairU };

struct Frame {
    Node* container;
    const void* key;
    std::size_t capacity;
    Position position;
};

bool digit(char value) { return value >= '0' && value <= '9'; }

int hexDigit(char value) {
    if (digit(value)) return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

Kind numberKind(std::string_view token) {
    const auto* cursor = token.data();
    const auto* end = cursor + token.size();
    if (*cursor == '-') ++cursor;
    if (cursor == end || !digit(*cursor)) return Kind::Invalid;
    if (*cursor++ != '0') while (cursor != end && digit(*cursor)) ++cursor;
    if (cursor == end) return Kind::Integer;
    if (*cursor == '.') {
        ++cursor;
        const auto* begin = cursor;
        while (cursor != end && digit(*cursor)) ++cursor;
        if (cursor == begin) return Kind::Invalid;
    }
    if (cursor != end && (*cursor == 'e' || *cursor == 'E')) {
        ++cursor;
        if (cursor != end && (*cursor == '+' || *cursor == '-')) ++cursor;
        const auto* begin = cursor;
        while (cursor != end && digit(*cursor)) ++cursor;
        if (cursor == begin) return Kind::Invalid;
    }
    return cursor == end ? Kind::Real : Kind::Invalid;
}

class Parser {
public:
    static const Node* parse(const void* input) {
        Parser parser(lyraStringLength(input));
        GcNativeRoots roots(input, parser.result, parser.frames);
        return parser.read(textView(input), true);
    }

    static Parser* create(std::size_t maximum) {
        auto* parser = ::new (lyraGcAllocTyped<Parser, offsetof(Parser, result), offsetof(Parser, frames)>()) Parser(maximum);
        GcNativeRoots roots(parser);
        lyraGcFinalizeUnordered(parser, [](void* value, void*) { static_cast<Parser*>(value)->~Parser(); });
        return parser;
    }

    const Node* read(std::string_view input, bool finish) {
        for (auto byte : input) {
            if (count == maximum) return invalid(sizeError);
            if (!consume(byte)) return errorAt();
            ++count;
            if (byte == '\n') { ++line; column = 1; }
            else ++column;
        }
        if (!finish) return nullptr;
        if (mode == Token::Number && !finishNumber()) return errorAt();
        if (mode != Token::Structure || level || !result) {
            fail("unexpected end of input");
            return errorAt();
        }
        return result;
    }

private:
    const Node* result{};
    Frame* frames{};
    // These views borrow key strings kept alive by the traced frames and their containers.
    std::vector<std::unordered_set<std::string_view>> keys;
    std::string token;
    std::string_view literal;
    const char* failure{};
    const std::size_t maximum;
    std::size_t level{}, count{}, line{1}, column{1};
    Token mode{Token::Structure};
    StringPart part{StringPart::Text};
    bool isKey{}, literalBool{}, literalNull{};
    std::uint32_t scalar{}, high{};
    unsigned hexCount{};

    explicit Parser(std::size_t maximum) : maximum(maximum) {}

    bool fail(const char* message) { failure = message; return false; }

    const Node* errorAt() const {
        if (failure == nestingError) return invalid(failure);
        char message[160];
        std::snprintf(message, sizeof(message), "JSON %zu:%zu: %s", line, column, failure);
        return invalid(message);
    }

    void addValue(Node* child) {
        if (!level) {
            gcWrite(this);
            result = child;
            return;
        }
        GcNativeRoots roots(child);
        auto& frame = frames[level - 1];
        auto* container = frame.container;
        if (container->size == frame.capacity) {
            frame.capacity = frame.capacity ? frame.capacity * 2 : 4;
            auto* expanded = entries(frame.capacity);
            if (container->size) std::memcpy(expanded, container->entries, container->size * sizeof(Entry));
            gcWrite(container);
            container->entries = expanded;
        }
        gcWrite(container->entries + container->size);
        container->entries[container->size++] = {frame.key, child};
        frame.key = nullptr;
        frame.position = Position::Next;
    }

    void open(Kind kind) {
        auto* container = node(kind);
        GcNativeRoots roots(container);
        addValue(container);
        if (!frames) {
            auto* storage = lyraGcAllocTyped<Frame, offsetof(Frame, container), offsetof(Frame, key)>(maxDepth + 1);
            gcWrite(this);
            frames = storage;
        }
        gcWrite(frames + level);
        frames[level++] = {container, nullptr, 0, Position::First};
        keys.emplace_back();
    }

    bool close() {
        keys.pop_back();
        frames[--level] = {};
        return true;
    }

    void startString(bool key) {
        mode = Token::String;
        part = StringPart::Text;
        token.clear();
        isKey = key;
    }

    bool finishString() {
        if (!lyraUtf8Valid(token.data(), token.size())) return fail("string is not UTF-8");
        if (isKey && token.find('\0') != std::string::npos) return fail("object keys cannot contain NUL");
        mode = Token::Structure;
        if (isKey) {
            auto& seen = keys.back();
            if (seen.contains(token)) return fail("duplicate object key");
            const auto* key = lyraStringFromBytes(token.data(), token.size());
            gcWrite(&frames[level - 1].key);
            frames[level - 1].key = key;
            frames[level - 1].position = Position::Colon;
            seen.insert(textView(key));
        } else {
            addValue(textNode(Kind::Text, lyraStringFromBytes(token.data(), token.size())));
        }
        return true;
    }

    bool stringEscape(char byte) {
        part = StringPart::Text;
        switch (byte) {
        case '"': case '\\': case '/': token.push_back(byte); break;
        case 'b': token.push_back('\b'); break;
        case 'f': token.push_back('\f'); break;
        case 'n': token.push_back('\n'); break;
        case 'r': token.push_back('\r'); break;
        case 't': token.push_back('\t'); break;
        case 'u': part = StringPart::Hex; scalar = hexCount = 0; break;
        default: return fail("invalid string escape");
        }
        return true;
    }

    bool unicodeDigit(char byte) {
        const auto value = hexDigit(byte);
        if (value < 0) return fail("invalid Unicode escape");
        scalar = (scalar << 4) | static_cast<unsigned>(value);
        if (++hexCount != 4) return true;
        if (high) {
            if (scalar < 0xdc00 || scalar > 0xdfff) return fail("invalid Unicode surrogate pair");
            scalar = 0x10000 + ((high - 0xd800) << 10) + (scalar - 0xdc00);
            high = 0;
        } else if (scalar >= 0xd800 && scalar <= 0xdfff) {
            if (scalar >= 0xdc00) return fail("unpaired Unicode low surrogate");
            high = scalar;
            part = StringPart::PairSlash;
            return true;
        }
        char bytes[4];
        token.append(bytes, lyra::utf8::encode(scalar, bytes));
        part = StringPart::Text;
        return true;
    }

    bool consumeString(char byte) {
        switch (part) {
        case StringPart::Text:
            if (byte == '"') return finishString();
            if (byte == '\\') { part = StringPart::Escape; return true; }
            if (static_cast<unsigned char>(byte) < 32) return fail("unescaped control character in string");
            token.push_back(byte);
            return true;
        case StringPart::Escape: return stringEscape(byte);
        case StringPart::Hex: return unicodeDigit(byte);
        case StringPart::PairSlash:
            if (byte != '\\') return fail("unpaired Unicode high surrogate");
            part = StringPart::PairU;
            return true;
        case StringPart::PairU:
            return byte == 'u' ? stringEscape(byte) : fail("unpaired Unicode high surrogate");
        }
        std::abort();
    }

    bool finishNumber() {
        mode = Token::Structure;
        const auto kind = numberKind(token);
        if (kind == Kind::Invalid) return fail("invalid number");
        if (kind == Kind::Real) {
            auto* real = json_loadb(token.data(), token.size(), JSON_DECODE_ANY, nullptr);
            if (!real) return fail("number is out of range for Float64");
            const auto number = json_real_value(real);
            json_decref(real);
            addValue(realNode(number));
            return true;
        }
        const auto* end = token.data() + token.size();
        if (token.front() == '-') {
            std::int64_t number;
            if (std::from_chars(token.data(), end, number).ec != std::errc{}) return fail("integer is out of range for Int64");
            addValue(integerNode(Kind::Integer, number));
        } else {
            std::uint64_t number;
            if (std::from_chars(token.data(), end, number).ec != std::errc{}) return fail("integer is out of range for UInt64");
            addValue(unsignedNode(number));
        }
        return true;
    }

    bool consumeLiteral(char byte) {
        if (byte != literal.front()) return fail("invalid literal");
        literal.remove_prefix(1);
        if (literal.empty()) {
            mode = Token::Structure;
            addValue(literalNull ? node(Kind::Null) : integerNode(Kind::Boolean, literalBool));
        }
        return true;
    }

    bool startValue(char byte) {
        if (level > maxDepth) return fail(nestingError);
        switch (byte) {
        case '{': open(Kind::Object); return true;
        case '[': open(Kind::Array); return true;
        case '"': startString(false); return true;
        case 'n': case 't': case 'f':
            mode = Token::Literal;
            literalNull = byte == 'n';
            literalBool = byte == 't';
            literal = literalNull ? "ull" : literalBool ? "rue" : "alse";
            return true;
        default:
            if (byte != '-' && !digit(byte)) return fail("expected a value");
            mode = Token::Number;
            token.assign(1, byte);
            return true;
        }
    }

    bool consume(char byte) {
        if (mode == Token::String) return consumeString(byte);
        if (mode == Token::Literal) return consumeLiteral(byte);
        if (mode == Token::Number) {
            if (digit(byte) || byte == '.' || byte == 'e' || byte == 'E' || byte == '+' || byte == '-') {
                token.push_back(byte);
                return true;
            }
            if (!finishNumber()) return false;
        }
        if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r') return true;
        if (!level) return result ? fail("trailing data after the root value") : startValue(byte);
        auto& frame = frames[level - 1];
        const auto object = frame.container->kind == Kind::Object;
        const auto closing = object ? '}' : ']';
        switch (frame.position) {
        case Position::First:
            if (byte == closing) return close();
            if (!object) return startValue(byte);
            [[fallthrough]];
        case Position::Key:
            if (byte != '"') return fail("expected an object key");
            startString(true);
            return true;
        case Position::Colon:
            if (byte != ':') return fail("expected ':' after an object key");
            frame.position = Position::Value;
            return true;
        case Position::Value: return startValue(byte);
        case Position::Next:
            if (byte == closing) return close();
            if (byte != ',') return fail("expected ',' or the end of the container");
            frame.position = object ? Position::Key : Position::Value;
            return true;
        }
        std::abort();
    }
};

}

extern "C" const Node* lyraJsonParse(const void* input) { return Parser::parse(input); }
extern "C" Parser* lyraJsonParser(std::int64_t maximum) { return Parser::create(maximum); }

extern "C" const Node* lyraJsonFeed(Parser* parser, const LyraByteSlice* source, std::uint8_t finish) {
    GcNativeRoots roots(parser, source);
    BufferLease lease(*source, false);
    if (!lease) return invalid(bufferError);
    return parser->read({lease.data(), source->size}, finish != 0);
}
