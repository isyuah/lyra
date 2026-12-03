#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lyraRuntime::json {

inline constexpr std::size_t maxDepth = 128;
inline constexpr char nestingError[] = "JSON nesting exceeds 128 levels";
inline constexpr char sizeError[] = "JSON exceeds its byte limit";
inline constexpr char bufferError[] = "JSON buffer range is busy";

enum class Kind : std::int64_t { Missing, Null, Object, Array, Text, Integer, Boolean, Decimal, Invalid, Unsigned, WideInteger };
struct Node;
struct Entry { const void* key; const Node* value; };
struct Node {
    Kind kind;
    // Containers use this slot for their content hash after construction.
    union { std::int64_t number; std::uint64_t unsignedNumber; };
    union { const void* text; const std::size_t* keyOrder; };
    std::size_t size;
    Entry* entries;
};

Node* node(Kind kind);
Node* textNode(Kind kind, const void* text);
Node* integerNode(Kind kind, std::int64_t number);
Node* unsignedNode(std::uint64_t number);
Node* numberNode(std::string_view literal, bool integralSyntax);
Node* invalid(const char* message);
Entry* entries(std::size_t count);
std::string_view textView(const void* value);
void finishContainer(Node* value);

}
