#include "encoding_legacy.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace lyraRuntime::encoding {
namespace {

struct Range { uint32_t first, last, mapped; };

#include "encoding-data/mappings.inc"

struct Map {
    const uint32_t* entries;
    const uint16_t* offsets;

    uint32_t find(uint32_t key) const {
        if (key < 0x80) return key;
        if (key > 0xffff) return invalidScalar;
        const auto group = key >> 8;
        const auto end = entries + offsets[group + 1];
        const auto record = std::lower_bound(entries + offsets[group], end, key << 16);
        return record != end && (*record >> 16) == key ? *record & 0xffff : invalidScalar;
    }
};

template<auto& entries>
constexpr auto offsets = [] {
    static_assert(std::size(entries) <= UINT16_MAX);
    std::array<uint16_t, 257> offsets{};
    std::size_t index = 0;
    for (std::size_t group = 0; group < offsets.size(); ++group) {
        while (index < std::size(entries) && (entries[index] >> 24) < group) ++index;
        offsets[group] = static_cast<uint16_t>(index);
    }
    return offsets;
}();

struct Codec { Map decode, encode; };

template<auto& decode, auto& encode>
constexpr Codec codec{{decode, offsets<decode>.data()}, {encode, offsets<encode>.data()}};

constexpr Codec codecs[]{
    codec<windows1252Decode, windows1252Encode>, codec<iso8859_1Decode, iso8859_1Encode>,
    codec<iso8859_2Decode, iso8859_2Encode>, codec<iso8859_3Decode, iso8859_3Encode>,
    codec<iso8859_4Decode, iso8859_4Encode>, codec<iso8859_5Decode, iso8859_5Encode>,
    codec<iso8859_6Decode, iso8859_6Encode>, codec<iso8859_7Decode, iso8859_7Encode>,
    codec<iso8859_8Decode, iso8859_8Encode>, codec<iso8859_9Decode, iso8859_9Encode>,
    codec<iso8859_10Decode, iso8859_10Encode>, codec<iso8859_11Decode, iso8859_11Encode>,
    codec<iso8859_13Decode, iso8859_13Encode>, codec<iso8859_14Decode, iso8859_14Encode>,
    codec<iso8859_15Decode, iso8859_15Encode>, codec<iso8859_16Decode, iso8859_16Encode>,
    codec<gbkDecode, gbkEncode>, codec<gb18030Decode, gb18030Encode>, codec<shiftJisDecode, shiftJisEncode>,
    codec<eucKrDecode, eucKrEncode>, codec<big5Decode, big5Encode>,
};
static_assert(std::size(codecs) == static_cast<unsigned>(Format::Big5) - static_cast<unsigned>(Format::Windows1252) + 1);

const Codec& codecFor(Format format) { return codecs[static_cast<unsigned>(format) - static_cast<unsigned>(Format::Windows1252)]; }

unsigned byte(char value) { return static_cast<unsigned char>(value); }
bool within(unsigned value, unsigned low, unsigned high) { return low <= value && value <= high; }
bool digit(unsigned value) { return within(value, 0x30, 0x39); }
bool gbLead(unsigned value) { return within(value, 0x81, 0xfe); }

constexpr unsigned supplementaryStart = 189000;

uint32_t mapped(std::span<const Range> ranges, uint32_t value) {
    const auto range = std::lower_bound(ranges.begin(), ranges.end(), value,
        [](const Range& range, uint32_t key) { return range.last < key; });
    return range != ranges.end() && range->first <= value ? range->mapped + value - range->first : invalidScalar;
}

std::size_t legacyWidth(Format format, std::span<const char> input) {
    if (input.empty() || format < Format::Gbk) return 1;
    const auto first = byte(input.front());
    if (format == Format::ShiftJis) return within(first, 0x81, 0x9f) || within(first, 0xe0, 0xef) ? 2 : 1;
    if (format == Format::EucKr) return within(first, 0xa1, 0xfe) ? 2 : 1;
    if (!gbLead(first)) return 1;
    return format == Format::Gb18030 && input.size() >= 2 && digit(byte(input[1])) ? 4 : 2;
}

std::size_t legacyInvalidByte(Format format, std::span<const char> input) {
    if (input.size() < 2) return std::string_view::npos;
    const auto second = byte(input[1]);
    if (format == Format::Gb18030 && digit(second)) {
        if (input.size() > 2 && !gbLead(byte(input[2]))) return 2;
        if (input.size() > 3 && !digit(byte(input[3]))) return 3;
    } else {
        const bool trail = [&] {
            switch (format) {
                case Format::Gbk: case Format::Gb18030: return within(second, 0x40, 0xfe) && second != 0x7f;
                case Format::ShiftJis: return within(second, 0x40, 0xfc) && second != 0x7f;
                case Format::EucKr: return within(second, 0xa1, 0xfe);
                case Format::Big5: return within(second, 0x40, 0x7e) || within(second, 0xa1, 0xfe);
                default: return true;
            }
        }();
        if (!trail) return 1;
    }
    return std::string_view::npos;
}

uint32_t legacyDecode(Format format, std::span<const char> input) {
    if (input.size() == 4) {
        auto ordinal = ((byte(input[0]) - 0x81) * 10 + byte(input[1]) - 0x30) * 1260 +
            (byte(input[2]) - 0x81) * 10 + byte(input[3]) - 0x30;
        if (ordinal < supplementaryStart) return mapped(gbFourToUnicode, ordinal);
        return ordinal < supplementaryStart + 0x100000 ? ordinal - supplementaryStart + 0x10000 : invalidScalar;
    }
    const auto key = input.size() == 1 ? byte(input[0]) : byte(input[0]) * 256 + byte(input[1]);
    return codecFor(format).decode.find(key);
}

std::size_t legacyEncode(Format format, uint32_t scalar, char* output) {
    const auto key = codecFor(format).encode.find(scalar);
    if (key <= 0xff) {
        output[0] = static_cast<char>(key);
        return 1;
    }
    if (key != invalidScalar) {
        output[0] = static_cast<char>(key >> 8);
        output[1] = static_cast<char>(key & 0xff);
        return 2;
    }
    if (format != Format::Gb18030) return 0;
    auto ordinal = scalar >= 0x10000 ? scalar - 0x10000 + supplementaryStart : mapped(gbUnicodeToFour, scalar);
    if (ordinal == invalidScalar) return 0;
    output[3] = static_cast<char>(0x30 + ordinal % 10);
    ordinal /= 10;
    output[2] = static_cast<char>(0x81 + ordinal % 126);
    ordinal /= 126;
    output[1] = static_cast<char>(0x30 + ordinal % 10);
    output[0] = static_cast<char>(0x81 + ordinal / 10);
    return 4;
}

constexpr LegacyCodecOps legacyOps{legacyWidth, legacyInvalidByte, legacyDecode, legacyEncode};

}

extern "C" void* lyraTextEncodingCreate(int64_t source, int64_t target) {
    return createTextConverter(static_cast<Format>(source), static_cast<Format>(target), legacyOps);
}

extern "C" void* lyraTextEncodingWhole(int64_t source, int64_t target, const void* input) {
    return convertText(static_cast<Format>(source), static_cast<Format>(target), input, legacyOps);
}

}
