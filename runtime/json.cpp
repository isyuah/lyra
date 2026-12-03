#include "decimal_detail.h"
#include "json_detail.h"
#include "managed.h"
#include "strings.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <lyra/value_hash.hpp>
#include <numeric>
#include <ranges>
#include <string>
#include <type_traits>
#include <vector>

namespace lyraRuntime::json {

Node* node(Kind kind) {
    auto* value = lyraGcAllocTyped<Node, offsetof(Node, text), offsetof(Node, entries)>();
    *value = {kind, {0}, {nullptr}, 0, nullptr};
    if (kind == Kind::Object) value->keyOrder = nullptr;
    return value;
}

Node* textNode(Kind kind, const void* text) {
    GcNativeRoots roots(text);
    auto* value = node(kind);
    value->text = text;
    return value;
}

Node* integerNode(Kind kind, std::int64_t number) {
    auto* value = node(kind);
    value->number = number;
    return value;
}

Node* unsignedNode(std::uint64_t number) {
    if (number <= std::numeric_limits<std::int64_t>::max()) return integerNode(Kind::Integer, static_cast<std::int64_t>(number));
    auto* value = node(Kind::Unsigned);
    value->unsignedNumber = number;
    return value;
}

Node* numberNode(std::string_view literal, bool integralSyntax) {
    if (integralSyntax) {
        if (literal.starts_with('-')) {
            std::int64_t number;
            if (std::from_chars(literal.begin(), literal.end(), number).ec == std::errc{}) return integerNode(Kind::Integer, number);
        } else {
            std::uint64_t number;
            if (std::from_chars(literal.begin(), literal.end(), number).ec == std::errc{}) return unsignedNode(number);
        }
        return textNode(Kind::WideInteger, lyraStringFromBytes(literal.data(), literal.size()));
    }
    const auto decimal = decimal::splitLiteral(literal);
    if (!decimal) return nullptr;
    auto* value = textNode(Kind::Decimal, lyraStringFromBytes(literal.data(), literal.size()));
    value->number = decimal->scale;
    return value;
}

Node* invalid(const char* message) {
    return textNode(Kind::Invalid, lyraStringFromBytes(message, std::strlen(message)));
}

Entry* entries(std::size_t count) {
    return lyraGcAllocTyped<Entry, offsetof(Entry, key), offsetof(Entry, value)>(count);
}

std::string_view textView(const void* value) {
    return {lyraStringBytes(value), lyraStringLength(value)};
}

namespace {

bool isNumber(Kind kind) {
    return kind == Kind::Integer || kind == Kind::Unsigned || kind == Kind::WideInteger || kind == Kind::Decimal;
}

struct NumberKey {
    char integerBuffer[32];
    std::string_view significant;
    __int128 scale;
    bool negative{};

    explicit NumberKey(const Node* value) : scale(value->kind == Kind::Decimal ? value->number : 0) {
        auto mantissa = numberMantissa(value);
        const bool negativeMantissa = mantissa.starts_with('-');
        if (negativeMantissa) mantissa.remove_prefix(1);
        const auto first = mantissa.find_first_not_of("0.");
        if (first == mantissa.npos) {
            significant = "0";
            scale = 0;
            return;
        }
        const auto last = mantissa.find_last_not_of("0.");
        const auto trailing = mantissa.substr(last + 1);
        // Removing each trailing zero removes one decimal place from the coefficient.
        scale -= trailing.size() - trailing.contains('.');
        significant = mantissa.substr(first, last - first + 1);
        negative = negativeMantissa;
    }
    NumberKey(const NumberKey&) = delete;
    NumberKey& operator=(const NumberKey&) = delete;

    auto digits() const { return significant | std::views::filter([](char digit) { return digit != '.'; }); }

private:
    std::string_view numberMantissa(const Node* value) {
        switch (value->kind) {
        case Kind::Integer: return {integerBuffer, std::to_chars(integerBuffer, integerBuffer + sizeof(integerBuffer), value->number).ptr};
        case Kind::Unsigned: return {integerBuffer, std::to_chars(integerBuffer, integerBuffer + sizeof(integerBuffer), value->unsignedNumber).ptr};
        case Kind::WideInteger: return textView(value->text);
        case Kind::Decimal: {
            const auto literal = textView(value->text);
            return literal.substr(0, literal.find_first_of("Ee"));
        }
        default: std::abort();
        }
    }
};

auto numberLocale() {
#ifdef _WIN32
    static const auto locale = _create_locale(LC_NUMERIC, "C");
#else
    static const auto locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
#endif
    if (!locale) std::abort();
    return locale;
}

template<class Float>
Float floatValue(const Node* value) {
    if (value->kind == Kind::Integer) return static_cast<Float>(value->number);
    if (value->kind == Kind::Unsigned) return static_cast<Float>(value->unsignedNumber);
    const std::string literal(textView(value->text));
    const auto locale = numberLocale();
#ifdef _WIN32
    if constexpr (std::is_same_v<Float, float>) return _strtof_l(literal.c_str(), nullptr, locale);
    else return _strtod_l(literal.c_str(), nullptr, locale);
#else
    if constexpr (std::is_same_v<Float, float>) return strtof_l(literal.c_str(), nullptr, locale);
    else return strtod_l(literal.c_str(), nullptr, locale);
#endif
}

const Entry& orderedEntry(const Node* value, std::size_t index) {
    return value->entries[value->kind == Kind::Object && value->keyOrder ? value->keyOrder[index] : index];
}

std::uint64_t hashSeed(Kind kind) { return lyra::mixValueHash(lyra::valueHashSeed, static_cast<std::uint64_t>(kind)); }

std::uint64_t contentHash(const Node* value) {
    if (!value) return hashSeed(Kind::Missing);
    switch (value->kind) {
    case Kind::Object: case Kind::Array: return value->hash;
    case Kind::Null: return hashSeed(Kind::Null);
    case Kind::Boolean: return lyra::mixValueHash(hashSeed(Kind::Boolean), value->number);
    case Kind::Text: return lyra::mixValueHash(hashSeed(Kind::Text), lyraStringHash(value->text));
    case Kind::Integer: case Kind::Unsigned: case Kind::WideInteger: case Kind::Decimal: {
        const NumberKey key(value);
        const auto scale = static_cast<unsigned __int128>(key.scale);
        auto hash = lyra::mixValueHash(hashSeed(Kind::Integer), key.negative);
        for (auto digit : key.digits()) hash = lyra::mixValueHash(hash, digit);
        hash = lyra::mixValueHash(hash, static_cast<std::uint64_t>(scale));
        return lyra::mixValueHash(hash, static_cast<std::uint64_t>(scale >> 64));
    }
    default: std::abort();
    }
}

bool equalNumbers(const Node* left, const Node* right) {
    if (left->kind == right->kind) {
        if (left->kind == Kind::Integer) return left->number == right->number;
        if (left->kind == Kind::Unsigned) return left->unsignedNumber == right->unsignedNumber;
        if (lyraStringEqual(left->text, right->text)) return true;
    }
    const NumberKey a(left), b(right);
    return a.scale == b.scale && a.negative == b.negative && std::ranges::equal(a.digits(), b.digits());
}

bool equalContent(const Node* left, const Node* right) {
    struct Frame { const Node* left; const Node* right; std::size_t next; };
    std::vector<Frame> stack;
    while (true) {
        if (left != right) {
            if (!left || !right) return false;
            if (isNumber(left->kind) && isNumber(right->kind)) {
                if (!equalNumbers(left, right)) return false;
            } else {
                if (left->kind != right->kind) return false;
                switch (left->kind) {
                case Kind::Null: break;
                case Kind::Boolean: if (left->number != right->number) return false; break;
                case Kind::Text: if (!lyraStringEqual(left->text, right->text)) return false; break;
                case Kind::Object: case Kind::Array:
                    if (left->size != right->size || left->hash != right->hash) return false;
                    stack.push_back({left, right, 0});
                    break;
                default: std::abort();
                }
            }
        }
        while (!stack.empty() && stack.back().next == stack.back().left->size) stack.pop_back();
        if (stack.empty()) return true;
        auto& frame = stack.back();
        const auto index = frame.next++;
        const auto& a = orderedEntry(frame.left, index);
        const auto& b = orderedEntry(frame.right, index);
        if (frame.left->kind == Kind::Object && !lyraStringEqual(a.key, b.key)) return false;
        left = a.value;
        right = b.value;
    }
}

}

void finishContainer(Node* value) {
    if (value->kind == Kind::Object && value->size > 1) {
        GcNativeRoots roots(value);
        auto* order = static_cast<std::size_t*>(lyraGcAllocAtomic(value->size * sizeof(std::size_t)));
        std::iota(order, order + value->size, std::size_t{0});
        std::sort(order, order + value->size, [value](std::size_t left, std::size_t right) {
            return lyraStringCompare(value->entries[left].key, value->entries[right].key) < 0;
        });
        gcWrite(&value->keyOrder);
        value->keyOrder = order;
    }
    auto hash = lyra::mixValueHash(hashSeed(value->kind), value->size);
    for (std::size_t index = 0; index < value->size; ++index) {
        const auto& entry = orderedEntry(value, index);
        if (value->kind == Kind::Object) hash = lyra::mixValueHash(hash, lyraStringHash(entry.key));
        hash = lyra::mixValueHash(hash, contentHash(entry.value));
    }
    value->hash = hash;
}

}

using namespace lyraRuntime::json;

extern "C" {
const Node* lyraJsonNull() { return node(Kind::Null); }
const Node* lyraJsonBool(std::uint8_t value) { return integerNode(Kind::Boolean, value); }
const Node* lyraJsonInt(std::int64_t value) { return integerNode(Kind::Integer, value); }
const Node* lyraJsonUInt(std::uint64_t value) { return unsignedNode(value); }
const Node* lyraJsonString(const void* text) { return textNode(Kind::Text, text); }
const Node* lyraJsonDecimal(const void* text) {
    lyraRuntime::GcNativeRoots roots(text);
    const auto literal = textView(text);
    auto* value = numberNode(literal, literal.find_first_of(".Ee") == literal.npos);
    if (!value) std::abort();
    return value;
}

Node* lyraJsonContainer(std::int64_t size, std::uint8_t object) {
    auto* value = node(object ? Kind::Object : Kind::Array);
    value->size = static_cast<std::size_t>(size);
    if (value->size) {
        lyraRuntime::GcNativeRoots roots(value);
        auto* storage = entries(value->size);
        lyraRuntime::gcWrite(value);
        value->entries = storage;
    }
    return value;
}

void lyraJsonSetEntry(Node* container, std::int64_t index, const void* key, const Node* value) {
    lyraRuntime::gcWrite(container->entries + index);
    container->entries[index] = {key, value};
}
void lyraJsonFinishContainer(Node* container) { finishContainer(container); }

std::int64_t lyraJsonKind(const Node* value) { return static_cast<std::int64_t>(value ? value->kind : Kind::Missing); }
std::int64_t lyraJsonSize(const Node* value) { return value ? static_cast<std::int64_t>(value->size) : 0; }
std::int64_t lyraJsonNumber(const Node* value) { return value->number; }
std::uint64_t lyraJsonUnsigned(const Node* value) { return value->unsignedNumber; }
float lyraJsonReadFloat32(const Node* value) { return floatValue<float>(value); }
double lyraJsonReadFloat64(const Node* value) { return floatValue<double>(value); }
std::uint8_t lyraJsonIsInteger(const Node* value) {
    if (!value) return false;
    switch (value->kind) {
    case Kind::Integer: case Kind::Unsigned: case Kind::WideInteger: return true;
    case Kind::Decimal: return value->number <= 0 || NumberKey(value).scale <= 0;
    default: return false;
    }
}
std::uint8_t lyraJsonIsFinite(double value) { return std::isfinite(value); }
std::uint8_t lyraJsonEqual(const Node* left, const Node* right) { return equalContent(left, right); }
std::int64_t lyraJsonHash(const Node* value) { return std::bit_cast<std::int64_t>(contentHash(value)); }
const void* lyraJsonText(const Node* value) { return value->text; }
const void* lyraJsonKey(const Node* value, std::int64_t index) {
    return value && value->kind == Kind::Object && index >= 0 && static_cast<std::size_t>(index) < value->size
        ? value->entries[index].key : lyraStringFromBytes("", 0);
}
const Node* lyraJsonIndex(const Node* value, std::int64_t index) {
    return value && value->kind == Kind::Array && index >= 0 && static_cast<std::size_t>(index) < value->size ? value->entries[index].value : nullptr;
}
const Node* lyraJsonFieldAt(const Node* value, std::int64_t index) {
    return value && value->kind == Kind::Object && index >= 0 && static_cast<std::size_t>(index) < value->size ? value->entries[index].value : nullptr;
}
const Node* lyraJsonField(const Node* value, const void* key) {
    if (!value || value->kind != Kind::Object) return nullptr;
    std::size_t begin = 0, end = value->size;
    while (begin < end) {
        const auto middle = begin + (end - begin) / 2;
        const auto& entry = orderedEntry(value, middle);
        const auto order = lyraStringCompare(entry.key, key);
        if (!order) return entry.value;
        if (order < 0) begin = middle + 1;
        else end = middle;
    }
    return nullptr;
}

std::uint8_t lyraJsonSimpleKey(const void* key) {
    const auto* bytes = lyraStringBytes(key);
    const auto size = lyraStringLength(key);
    for (std::size_t index = 0; index < size; ++index) {
        auto byte = bytes[index];
        if (!(byte == '_' || (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (index && byte >= '0' && byte <= '9'))) return false;
    }
    return size != 0;
}

const void* lyraJsonIntText(std::int64_t value) {
    char buffer[32];
    auto converted = std::to_chars(buffer, buffer + sizeof(buffer), value);
    return lyraStringFromBytes(buffer, converted.ptr - buffer);
}

const void* lyraJsonNumberText(const Node* value) {
    if (value->kind == Kind::Integer) return lyraJsonIntText(value->number);
    if (value->kind == Kind::Unsigned) return lyraUIntText(value->unsignedNumber);
    return value->text;
}
}
