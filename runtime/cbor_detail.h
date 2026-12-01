#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace lyraRuntime::cbor {

enum class Kind : std::uint8_t { Missing, Unsigned, Negative, Bytes, Text, Array, Map, Tag, Simple, Float, Error };
enum class Error : std::uint64_t { Malformed, Truncated, InvalidUtf8, DuplicateKey, Limit, Depth, Busy };
inline constexpr auto noOffset = std::numeric_limits<std::size_t>::max();
inline constexpr unsigned maxDepthCap = 128;

struct Node {
    Kind kind;
    unsigned depth;
    std::uint64_t argument;
    std::size_t size;
    union { const void* content; const Node** children; };
};

Node* node(Kind kind, std::uint64_t argument = 0);
Node* dataNode(Kind kind, const void* data);
Node* error(Error kind, const char* message, std::size_t offset = noOffset);
const Node** allocateChildren(std::size_t count);
void setChild(Node* value, std::size_t index, const Node* child);
std::string_view dataView(const void* data);
std::uint64_t decodeFloat(std::uint64_t argument, unsigned width);

struct KeyHash { std::size_t operator()(const Node* value) const; };
struct KeyEqual { bool operator()(const Node* left, const Node* right) const; };

}
