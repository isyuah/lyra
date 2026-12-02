#include "json_detail.h"
#include "managed.h"
#include "strings.h"

#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>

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

Node* realNode(double number) {
    auto* value = node(Kind::Real);
    value->real = number;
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
}

using namespace lyraRuntime::json;

extern "C" {
const Node* lyraJsonNull() { return node(Kind::Null); }
const Node* lyraJsonBool(std::uint8_t value) { return integerNode(Kind::Boolean, value); }
const Node* lyraJsonInt(std::int64_t value) { return integerNode(Kind::Integer, value); }
const Node* lyraJsonUInt(std::uint64_t value) { return unsignedNode(value); }
const Node* lyraJsonFloat(double real) { return realNode(real); }
const Node* lyraJsonString(const void* text) { return textNode(Kind::Text, text); }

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
double lyraJsonReal(const Node* value) { return value->real; }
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
}
