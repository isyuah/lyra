#include "managed.h"
#include "strings.h"
#include <lyra/utf8.hpp>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <utf8proc.h>

namespace {

constexpr utf8proc_option_t normalization[] = {
    static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_COMPOSE),
    static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_DECOMPOSE),
    static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_COMPAT | UTF8PROC_COMPOSE),
    static_cast<utf8proc_option_t>(UTF8PROC_STABLE | UTF8PROC_COMPAT | UTF8PROC_DECOMPOSE),
    UTF8PROC_CASEFOLD,
};

const uint8_t* bytes(const void* source) { return reinterpret_cast<const uint8_t*>(lyraStringBytes(source)); }

struct Boundary { int64_t byte, scalars; };

std::size_t scalar(const uint8_t* position, std::size_t available, int32_t& result) {
    const auto size = utf8proc_iterate(position, static_cast<utf8proc_ssize_t>(available), &result);
    if (size < 1) std::abort();
    return static_cast<std::size_t>(size);
}

}

extern "C" const void* lyraUnicodeVersion() {
    const auto* version = utf8proc_unicode_version();
    return lyraStringFromBytes(version, std::strlen(version));
}

extern "C" int64_t lyraUnicodeCategory(uint32_t scalar) { return utf8proc_category(static_cast<int32_t>(scalar)); }

extern "C" const void* lyraUnicodeMap(const void* input, int64_t mode) {
    lyraRuntime::GcNativeRoots roots(input);
    uint8_t* output = nullptr;
    const auto length = utf8proc_map(bytes(input), static_cast<utf8proc_ssize_t>(lyraStringLength(input)), &output, normalization[mode]);
    if (length < 0) std::abort();
    auto* result = lyraStringFromBytes(reinterpret_cast<char*>(output), static_cast<std::size_t>(length));
    std::free(output);
    return result;
}

extern "C" const void* lyraUnicodeSimpleCase(const void* input, uint8_t upper) {
    lyraRuntime::GcNativeRoots roots(input);
    const auto* source = bytes(input);
    const auto length = lyraStringLength(input);
    std::string output;
    output.reserve(length);
    for (std::size_t start = 0; start < length;) {
        int32_t point;
        start += scalar(source + start, length - start, point);
        const auto mapped = upper ? utf8proc_toupper(point) : utf8proc_tolower(point);
        char encoded[4];
        const auto count = lyra::utf8::encode(static_cast<uint32_t>(mapped), encoded);
        output.append(encoded, count);
    }
    return lyraStringFromBytes(output.data(), output.size());
}

extern "C" Boundary* lyraUnicodeNextGrapheme(const void* input, int64_t start) {
    lyraRuntime::GcNativeRoots roots(input);
    const auto* source = bytes(input);
    const auto length = lyraStringLength(input);
    auto offset = static_cast<std::size_t>(start);
    int32_t previous, state = 0;
    offset += scalar(source + offset, length - offset, previous);
    int64_t count = 1;
    while (offset < length) {
        int32_t next;
        const auto width = scalar(source + offset, length - offset, next);
        if (utf8proc_grapheme_break_stateful(previous, next, &state)) break;
        offset += width;
        previous = next;
        ++count;
    }
    return ::new (lyraGcAllocAtomic(sizeof(Boundary))) Boundary{static_cast<int64_t>(offset), count};
}

extern "C" int64_t lyraUnicodeBoundaryByte(const Boundary* span) { return span->byte; }
extern "C" int64_t lyraUnicodeBoundaryScalars(const Boundary* span) { return span->scalars; }
