#include "managed.h"
#include "strings.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <tomlc17.h>

namespace {
enum class Kind : std::int64_t { Missing, Table, Array, Text, Integer, Boolean, Float, Date, Time, LocalDateTime, DateTime, Error };
struct Node;
struct Entry { const void* key; const Node* value; };
struct Node {
    Kind kind;
    union { std::int64_t integer; double real; const void* text; Entry* entries; } data;
    std::size_t size;
};

Node* node(Kind kind) {
    auto* value = kind == Kind::Integer || kind == Kind::Boolean || kind == Kind::Float
        ? lyraGcAllocTyped<Node>() : lyraGcAllocTyped<Node, offsetof(Node, data)>();
    *value = {kind, {}, 0};
    return value;
}

const void* text(const char* bytes) { return lyraStringFromBytes(bytes, std::strlen(bytes)); }

const Node* textNode(Kind kind, const void* content) {
    lyraRuntime::GcNativeRoots roots(content);
    auto* value = node(kind);
    value->data.text = content;
    return value;
}

const Node* error(const char* message) { return textNode(Kind::Error, text(message)); }

const Node* temporal(const toml_datum_t& datum, Kind kind) {
    const auto& parts = datum.u.ts;
    char buffer[64];
    auto* end = buffer;
    if (kind != Kind::Time) {
        end += std::snprintf(end, sizeof(buffer), "%04d-%02d-%02d", parts.year, parts.month, parts.day);
    }
    if (kind != Kind::Date) {
        if (kind != Kind::Time) *end++ = 'T';
        end += std::snprintf(end, buffer + sizeof(buffer) - end, "%02d:%02d:%02d", parts.hour, parts.minute, parts.second);
        if (parts.nsec) {
            end += std::snprintf(end, buffer + sizeof(buffer) - end, ".%09d", parts.nsec);
            while (end[-1] == '0') --end;
        }
    }
    if (kind == Kind::DateTime) {
        if (parts.tz == 0) *end++ = 'Z';
        else {
            const auto offset = parts.tz == TOML_UNKNOWN_OFFSET ? 0 : std::abs(parts.tz);
            end += std::snprintf(end, buffer + sizeof(buffer) - end, "%c%02d:%02d", parts.tz < 0 ? '-' : '+', offset / 60, offset % 60);
        }
    }
    return textNode(kind, lyraStringFromBytes(buffer, end - buffer));
}

const Node* copy(const toml_datum_t& item, unsigned depth) {
    if (depth > 128) return error("TOML nesting exceeds 128 levels");
    switch (item.type) {
        case TOML_TABLE: case TOML_ARRAY: {
            bool table = item.type == TOML_TABLE;
            auto* value = node(table ? Kind::Table : Kind::Array);
            const Node* child = nullptr;
            lyraRuntime::GcNativeRoots roots(value, child);
            value->size = table ? item.u.tab.size : item.u.arr.size;
            if (value->size) {
                auto* entries = lyraGcAllocTyped<Entry, offsetof(Entry, key), offsetof(Entry, value)>(value->size);
                lyraRuntime::gcWrite(value);
                value->data.entries = entries;
            }
            for (std::size_t index = 0; index < value->size; ++index) {
                child = copy(table ? item.u.tab.value[index] : item.u.arr.elem[index], depth + 1);
                if (child->kind == Kind::Error) return child;
                auto key = table ? lyraStringFromBytes(item.u.tab.key[index], item.u.tab.len[index]) : nullptr;
                lyraRuntime::gcWrite(value->data.entries + index);
                value->data.entries[index] = {key, child};
            }
            return value;
        }
        case TOML_STRING: return textNode(Kind::Text, lyraStringFromBytes(item.u.str.ptr, item.u.str.len));
        case TOML_INT64: case TOML_BOOLEAN: {
            auto* value = node(item.type == TOML_BOOLEAN ? Kind::Boolean : Kind::Integer);
            value->data.integer = item.type == TOML_BOOLEAN ? item.u.boolean : item.u.int64;
            return value;
        }
        case TOML_FP64: {
            auto* value = node(Kind::Float);
            value->data.real = item.u.fp64;
            return value;
        }
        case TOML_DATE: return temporal(item, Kind::Date);
        case TOML_TIME: return temporal(item, Kind::Time);
        case TOML_DATETIME: return temporal(item, Kind::LocalDateTime);
        case TOML_DATETIMETZ: return temporal(item, Kind::DateTime);
        default: std::abort();
    }
}

const void* floatText(double value, const void* digits) {
    if (std::isnan(value)) return text(std::signbit(value) ? "-nan" : "nan");
    if (std::isinf(value)) return text(std::signbit(value) ? "-inf" : "inf");
    const char* bytes = lyraStringBytes(digits);
    auto size = lyraStringLength(digits);
    if (std::memchr(bytes, '.', size) || std::memchr(bytes, 'e', size)) return digits;
    const void* suffix = nullptr;
    lyraRuntime::GcNativeRoots roots(digits, suffix);
    suffix = text(".0");
    return lyraStringConcat(digits, suffix);
}
}

extern "C" {
const Node* lyraTomlParse(const void* source) {
    lyraRuntime::GcNativeRoots sourceRoot(source);
    auto size = lyraStringLength(source);
    auto bytes = lyraStringBytes(source);
    if (size > 16 * 1024 * 1024) return error("TOML input exceeds 16 MiB");
    if (std::memchr(bytes, '\0', size)) return error("TOML input contains an unescaped NUL");
    if (!lyraUtf8Valid(bytes, size)) return error("TOML input is not UTF-8");
    auto* buffer = static_cast<char*>(lyraGcAllocAtomic(size + 1));
    lyraRuntime::GcNativeRoots bufferRoot(buffer);
    std::memcpy(buffer, bytes, size);
    buffer[size] = '\0';
    auto document = toml_parse(buffer, static_cast<int>(size));
    if (!document.ok) return error(document.errmsg);
    auto* value = copy(document.toptab, 0);
    toml_free(document);
    return value;
}

std::int64_t lyraTomlKind(const Node* node) { return static_cast<std::int64_t>(node ? node->kind : Kind::Missing); }
std::int64_t lyraTomlSize(const Node* node) { return node ? static_cast<std::int64_t>(node->size) : 0; }
std::int64_t lyraTomlInteger(const Node* node) { return node->data.integer; }
double lyraTomlFloat(const Node* node) { return node->data.real; }
const void* lyraTomlText(const Node* node) { return node->data.text; }
const void* lyraTomlKey(const Node* node, std::int64_t index) {
    return node && node->kind == Kind::Table && index >= 0 && static_cast<std::size_t>(index) < node->size ? node->data.entries[index].key : text("");
}
const Node* lyraTomlItem(const Node* node, std::int64_t index) {
    return node && node->kind == Kind::Array && index >= 0 && static_cast<std::size_t>(index) < node->size ? node->data.entries[index].value : nullptr;
}
const Node* lyraTomlField(const Node* node, const void* key) {
    if (node && node->kind == Kind::Table) for (std::size_t index = 0; index < node->size; ++index) {
        const auto& entry = node->data.entries[index];
        if (lyraStringEqual(entry.key, key)) return entry.value;
    }
    return nullptr;
}

const void* lyraTomlQuote(const void* input) {
    lyraRuntime::GcNativeRoots inputRoot(input);
    auto size = lyraStringLength(input);
    if (size > (std::numeric_limits<std::size_t>::max() - 2) / 6) std::abort();
    auto bytes = reinterpret_cast<const unsigned char*>(lyraStringBytes(input));
    std::size_t length = 2;
    for (std::size_t index = 0; index < size; ++index) {
        auto byte = bytes[index];
        length += byte < 32 || byte == 127 ? 6 : (byte == '"' || byte == '\\' ? 2 : 1);
    }
    auto* buffer = static_cast<char*>(lyraGcAllocAtomic(length));
    lyraRuntime::GcNativeRoots bufferRoot(buffer);
    auto* out = buffer;
    *out++ = '"';
    constexpr char hex[] = "0123456789ABCDEF";
    for (std::size_t index = 0; index < size; ++index) {
        auto byte = bytes[index];
        if (byte < 32 || byte == 127) {
            std::memcpy(out, "\\u00", 4);
            out += 4;
            *out++ = hex[byte >> 4];
            *out++ = hex[byte & 15];
        } else {
            if (byte == '"' || byte == '\\') *out++ = '\\';
            *out++ = static_cast<char>(byte);
        }
    }
    *out = '"';
    return lyraStringFromBytes(buffer, length);
}

const void* lyraTomlFloat32Text(float value) { return floatText(value, lyraFloat32Text(value)); }
const void* lyraTomlFloat64Text(double value) { return floatText(value, lyraFloat64Text(value)); }
std::uint8_t lyraTomlIsFinite(double value) { return std::isfinite(value); }
}
