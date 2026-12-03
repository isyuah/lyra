#include "decimal_detail.h"
#include "json_detail.h"
#include "managed.h"
#include "strings.h"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

namespace lyraRuntime::json {

Node* node(Kind kind) {
    auto* value = lyraGcAllocTyped<Node, offsetof(Node, text), offsetof(Node, entries)>();
    *value = {kind, {0}, nullptr, 0, nullptr};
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

struct NumericKey { std::string digits; __int128 scale; };

NumericKey numericKey(const Node* value) {
    NumericKey key;
    switch (value->kind) {
    case Kind::Integer: key = {std::to_string(value->number), 0}; break;
    case Kind::Unsigned: key = {std::to_string(value->unsignedNumber), 0}; break;
    case Kind::WideInteger: key = {std::string(textView(value->text)), 0}; break;
    case Kind::Decimal: {
        const auto literal = textView(value->text);
        key = {decimal::coefficient(literal.substr(0, literal.find_first_of("Ee")), true), value->number};
        break;
    }
    default: std::abort();
    }
    if (key.digits == "0") return {"0", 0};
    const auto significant = key.digits.find_last_not_of('0') + 1;
    key.scale -= key.digits.size() - significant;
    key.digits.resize(significant);
    return key;
}

template<class Float>
Float floatValue(const Node* value) {
    if (value->kind == Kind::Integer) return static_cast<Float>(value->number);
    if (value->kind == Kind::Unsigned) return static_cast<Float>(value->unsignedNumber);
    const auto literal = textView(value->text);
    Float number;
    const auto converted = std::from_chars(literal.begin(), literal.end(), number, std::chars_format::general);
    if (converted.ec == std::errc{}) return number;
    if (converted.ec != std::errc::result_out_of_range) std::abort();
    const auto key = numericKey(value);
    const auto digitCount = key.digits.size() - key.digits.starts_with('-');
    const auto magnitude = key.digits == "0" || key.scale >= digitCount ? Float{0} : std::numeric_limits<Float>::infinity();
    return literal.starts_with('-') ? -magnitude : magnitude;
}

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
    case Kind::Decimal: {
        if (value->number <= 0) return true;
        const auto literal = textView(value->text);
        const auto mantissa = literal.substr(0, literal.find_first_of("Ee"));
        const auto lastDigit = mantissa.find_last_not_of("0.-");
        if (lastDigit == mantissa.npos) return true;
        const auto trailing = mantissa.substr(lastDigit + 1);
        return trailing.size() - (trailing.find('.') != trailing.npos) >= static_cast<std::uint64_t>(value->number);
    }
    default: return false;
    }
}
std::uint8_t lyraJsonIsFinite(double value) { return std::isfinite(value); }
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
    if (value && value->kind == Kind::Object) for (std::size_t index = 0; index < value->size; ++index) {
        if (lyraStringEqual(key, value->entries[index].key)) return value->entries[index].value;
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
