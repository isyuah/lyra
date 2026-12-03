#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace lyraRuntime::encoding {

enum class Format {
    Hex, Base32, Base32Hex, Base64, Base64Url, Ascii85, Utf8, Utf16LE, Utf16BE, Utf32LE, Utf32BE,
    Windows1252, Iso8859_1, Iso8859_2, Iso8859_3, Iso8859_4, Iso8859_5, Iso8859_6, Iso8859_7, Iso8859_8,
    Iso8859_9, Iso8859_10, Iso8859_11, Iso8859_13, Iso8859_14, Iso8859_15, Iso8859_16,
    Gbk, Gb18030, ShiftJis, EucKr, Big5,
};

constexpr auto invalidScalar = UINT32_MAX;

struct LegacyCodecOps {
    std::size_t (*width)(Format, std::span<const char>);
    std::size_t (*invalidByte)(Format, std::span<const char>);
    std::uint32_t (*decode)(Format, std::span<const char>);
    std::size_t (*encode)(Format, std::uint32_t, char*);
};

void* createTextConverter(Format source, Format target, const LegacyCodecOps& codecs);
void* convertText(Format source, Format target, const void* input, const LegacyCodecOps& codecs);

}
