#include "cbor_detail.h"
#include "managed.h"
#include "strings.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace lyraRuntime::cbor {

Node* node(Kind kind, std::uint64_t argument) {
    auto* value = lyraGcAllocTyped<Node, offsetof(Node, content)>();
    *value = {kind, 0, argument, 0, {nullptr}};
    return value;
}

Node* dataNode(Kind kind, const void* data) {
    GcNativeRoots roots(data);
    auto* value = node(kind);
    value->content = data;
    value->size = lyraStringLength(data);
    return value;
}

Node* error(Error kind, const char* message, std::size_t offset) {
    auto* value = dataNode(Kind::Error, lyraStringFromBytes(message, std::strlen(message)));
    value->argument = static_cast<std::uint64_t>(kind);
    value->size = offset;
    return value;
}

const Node** allocateChildren(std::size_t count) { return lyraGcAllocRefs<const Node*>(count); }

void setChild(Node* value, std::size_t index, const Node* child) {
    gcWrite(value->children + index);
    value->children[index] = child;
    value->depth = std::max(value->depth, std::min(maxDepthCap + 1, child->depth + 1));
}

std::string_view dataView(const void* data) { return {lyraStringBytes(data), lyraStringLength(data)}; }

namespace {
constexpr std::uint64_t sign = 0x8000'0000'0000'0000;
constexpr std::uint64_t exponent = 0x7ff0'0000'0000'0000;

std::uint64_t floatKey(std::uint64_t bits) {
    const auto magnitude = bits & ~sign;
    return !magnitude || magnitude > exponent ? magnitude : bits;
}

std::size_t combine(std::size_t seed, std::size_t value) {
    return seed ^ (value + 0x9e37'79b9'7f4a'7c15 + (seed << 6) + (seed >> 2));
}
}

std::uint64_t decodeFloat(std::uint64_t argument, unsigned width) {
    if (width == 8) return argument;
    if (width == 4) {
        const auto bits = static_cast<std::uint32_t>(argument);
        if ((bits & 0x7f80'0000) == 0x7f80'0000) return ((bits & 0x8000'0000) ? sign : 0) | exponent | ((bits & 0x007f'ffffULL) << 29);
        return std::bit_cast<std::uint64_t>(static_cast<double>(std::bit_cast<float>(bits)));
    }
    const auto scale = static_cast<int>((argument >> 10) & 31);
    const auto fraction = argument & 1023;
    const auto negative = argument & 0x8000;
    if (scale == 31) return (negative ? sign : 0) | exponent | (fraction << 42);
    const auto value = scale ? std::ldexp(static_cast<double>(1024 + fraction), scale - 25)
                             : std::ldexp(static_cast<double>(fraction), -24);
    return std::bit_cast<std::uint64_t>(value) | (negative ? sign : 0);
}

std::size_t KeyHash::operator()(const Node* value) const {
    const auto kind = static_cast<std::size_t>(value->kind);
    switch (value->kind) {
    case Kind::Text: case Kind::Bytes: return combine(kind, std::hash<std::string_view>{}(dataView(value->content)));
    case Kind::Float: return combine(kind, floatKey(value->argument));
    case Kind::Tag: return combine(combine(kind, value->argument), (*this)(value->children[0]));
    case Kind::Array: {
        auto hash = combine(kind, value->size);
        for (std::size_t i = 0; i < value->size; ++i) hash = combine(hash, (*this)(value->children[i]));
        return hash;
    }
    case Kind::Map: {
        auto hash = combine(kind, value->size);
        for (std::size_t i = 0; i < value->size; i += 2) hash += combine((*this)(value->children[i]), (*this)(value->children[i + 1]));
        return hash;
    }
    default: return combine(kind, value->argument);
    }
}

bool KeyEqual::operator()(const Node* left, const Node* right) const {
    if (left == right) return true;
    if (left->kind != right->kind || left->size != right->size) return false;
    switch (left->kind) {
    case Kind::Text: case Kind::Bytes: return dataView(left->content) == dataView(right->content);
    case Kind::Float: return floatKey(left->argument) == floatKey(right->argument);
    case Kind::Tag: return left->argument == right->argument && (*this)(left->children[0], right->children[0]);
    case Kind::Array:
        for (std::size_t i = 0; i < left->size; ++i) if (!(*this)(left->children[i], right->children[i])) return false;
        return true;
    case Kind::Map: {
        std::unordered_map<const Node*, const Node*, KeyHash, KeyEqual> pairs;
        for (std::size_t i = 0; i < right->size; i += 2) pairs.emplace(right->children[i], right->children[i + 1]);
        for (std::size_t i = 0; i < left->size; i += 2) {
            const auto pair = pairs.find(left->children[i]);
            if (pair == pairs.end() || !(*this)(left->children[i + 1], pair->second)) return false;
        }
        return true;
    }
    default: return left->argument == right->argument;
    }
}

}

using namespace lyraRuntime::cbor;

extern "C" const Node* lyraCborScalar(std::int64_t kind, std::uint64_t argument) { return node(static_cast<Kind>(kind), argument); }
extern "C" const Node* lyraCborFloat(double value) { return node(Kind::Float, std::bit_cast<std::uint64_t>(value)); }
extern "C" const Node* lyraCborBytes(const void* data) { return dataNode(Kind::Bytes, data); }
extern "C" const Node* lyraCborText(const void* data) { return dataNode(Kind::Text, data); }

extern "C" Node* lyraCborCompound(std::int64_t kind, std::uint64_t argument, std::int64_t size) {
    auto* value = node(static_cast<Kind>(kind), argument);
    lyraRuntime::GcNativeRoots roots(value);
    value->size = static_cast<std::size_t>(size);
    if (size) {
        auto* children = allocateChildren(value->size);
        lyraRuntime::gcWrite(value);
        value->children = children;
    }
    return value;
}

extern "C" void lyraCborSet(Node* node, std::int64_t index, const Node* child) {
    setChild(node, index, child);
}

extern "C" const Node* lyraCborCheckMap(const Node* map) {
    if (map->depth > maxDepthCap) return error(Error::Depth, "map exceeds the supported nesting depth");
    std::unordered_set<const Node*, KeyHash, KeyEqual> keys;
    for (std::size_t i = 0; i < map->size; i += 2) {
        if (!keys.insert(map->children[i]).second) return error(Error::DuplicateKey, "duplicate map key");
    }
    return nullptr;
}

extern "C" std::int64_t lyraCborKind(const Node* node) { return static_cast<std::int64_t>(node ? node->kind : Kind::Missing); }
extern "C" std::int64_t lyraCborSize(const Node* node) { return static_cast<std::int64_t>(node->size); }
extern "C" std::uint64_t lyraCborArgument(const Node* node) { return node->argument; }
extern "C" double lyraCborNumber(const Node* node) { return std::bit_cast<double>(node->argument); }
extern "C" const void* lyraCborContent(const Node* node) { return node->content; }
extern "C" const void* lyraCborStringContent(const Node* node) { return node->content; }
extern "C" const Node* lyraCborChild(const Node* node, std::int64_t index) { return node->children[index]; }
