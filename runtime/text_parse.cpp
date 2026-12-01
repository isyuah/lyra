#include "strings.h"

#include <charconv>
#include <array>
#include <cmath>

extern "C" int64_t lyraTextParseFloat(const void* text, double* output) {
    auto first = lyraStringBytes(text);
    auto last = first + lyraStringLength(text);
    if (first != last && *first == '+') {
        ++first;
        if (first == last || *first == '-' || *first == '+') return 1;
    }
    auto [end, error] = std::from_chars(first, last, *output, std::chars_format::general);
    if (end != last || error == std::errc::invalid_argument) return 1;
    if (error == std::errc::result_out_of_range) return 2;
    return std::isfinite(*output) ? 0 : 1;
}

namespace {

template<class Value>
const void* formatInteger(Value value, int64_t radix) {
    std::array<char, 65> buffer;
    const auto formatted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, static_cast<int>(radix));
    return lyraStringFromBytes(buffer.data(), static_cast<std::size_t>(formatted.ptr - buffer.data()));
}

}

extern "C" const void* lyraTextFormatInt(int64_t value, int64_t radix) { return formatInteger(value, radix); }
extern "C" const void* lyraTextFormatUInt(uint64_t value, int64_t radix) { return formatInteger(value, radix); }

extern "C" const void* lyraTextFormatFloat(double value, int64_t style, int64_t precision) {
    constexpr std::chars_format styles[] = {std::chars_format::general, std::chars_format::fixed, std::chars_format::scientific};
    std::array<char, 1024> buffer;
    auto* end = buffer.data() + buffer.size();
    const auto mode = styles[style];
    const auto formatted = precision < 0 ? std::to_chars(buffer.data(), end, value, mode)
        : std::to_chars(buffer.data(), end, value, mode, static_cast<int>(precision));
    return lyraStringFromBytes(buffer.data(), static_cast<std::size_t>(formatted.ptr - buffer.data()));
}
