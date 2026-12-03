#include "decimal_detail.h"
#include "managed.h"
#include "strings.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <new>
#include <string>
#include <string_view>

namespace {

struct Decimal { const void* coefficient; int64_t scale; };

std::string_view text(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }
bool digit(char c) { return c >= '0' && c <= '9'; }

const Decimal* parts(std::string_view input, int64_t scale, bool allowPoint) {
    const auto digits = lyraRuntime::decimal::coefficient(input, allowPoint);
    if (digits.empty()) return nullptr;
    auto* managed = lyraStringFromBytes(digits.data(), digits.size());
    lyraRuntime::GcNativeRoots roots(managed);
    return ::new (lyraGcAllocTyped<Decimal, offsetof(Decimal, coefficient)>()) Decimal{managed, scale};
}

}

namespace lyraRuntime::decimal {

std::optional<Literal> splitLiteral(std::string_view input) {
    const auto exponentAt = input.find_first_of("Ee");
    const auto mantissa = input.substr(0, exponentAt);
    const auto point = mantissa.find('.');
    __int128 scale = point == mantissa.npos ? 0 : mantissa.size() - point - 1;
    if (exponentAt != input.npos) {
        auto exponentText = input.substr(exponentAt + 1);
        const bool negative = exponentText.starts_with('-');
        if (negative || exponentText.starts_with('+')) exponentText.remove_prefix(1);
        uint64_t exponent;
        auto [end, error] = std::from_chars(exponentText.begin(), exponentText.end(), exponent);
        if (error != std::errc{} || end != exponentText.end()) return std::nullopt;
        scale += negative ? static_cast<__int128>(exponent) : -static_cast<__int128>(exponent);
    }
    if (scale < INT64_MIN || scale > INT64_MAX) return std::nullopt;
    return Literal{mantissa, static_cast<int64_t>(scale)};
}

std::string coefficient(std::string_view mantissa, bool allowPoint) {
    const bool negative = mantissa.starts_with('-');
    if (negative || mantissa.starts_with('+')) mantissa.remove_prefix(1);
    std::string digits;
    digits.reserve(mantissa.size() + negative);
    bool haveDigit = false;
    for (auto byte : mantissa) {
        if (byte == '.' && allowPoint) { allowPoint = false; continue; }
        if (!digit(byte)) return {};
        haveDigit = true;
        if (byte != '0' || !digits.empty()) digits.push_back(byte);
    }
    if (!haveDigit) return {};
    if (digits.empty()) return "0";
    if (negative) digits.insert(digits.begin(), '-');
    return digits;
}

}

extern "C" const Decimal* lyraDecimalParts(const void* coefficient, int64_t scale) {
    lyraRuntime::GcNativeRoots roots(coefficient);
    return parts(text(coefficient), scale, false);
}

extern "C" const Decimal* lyraDecimalParse(const void* source) {
    lyraRuntime::GcNativeRoots roots(source);
    const auto literal = lyraRuntime::decimal::splitLiteral(text(source));
    return literal ? parts(literal->mantissa, literal->scale, true) : nullptr;
}

extern "C" const void* lyraDecimalCoefficient(const Decimal* value) { return value->coefficient; }
extern "C" int64_t lyraDecimalScale(const Decimal* value) { return value->scale; }

extern "C" int64_t lyraDecimalCompare(const void* left, int64_t leftScale, const void* right, int64_t rightScale) {
    auto a = text(left);
    auto b = text(right);
    if (a == "0" || b == "0") {
        const auto sign = [](std::string_view value) { return value == "0" ? 0 : value.starts_with('-') ? -1 : 1; };
        return (sign(a) > sign(b)) - (sign(a) < sign(b));
    }
    const bool negative = a.starts_with('-');
    if (negative != b.starts_with('-')) return negative ? -1 : 1;
    a.remove_prefix(negative);
    b.remove_prefix(negative);
    const __int128 aOrder = static_cast<__int128>(a.size()) - leftScale;
    const __int128 bOrder = static_cast<__int128>(b.size()) - rightScale;
    const auto direction = negative ? -1 : 1;
    if (aOrder != bOrder) return aOrder < bOrder ? -direction : direction;
    const auto size = std::max(a.size(), b.size());
    for (std::size_t index = 0; index < size; ++index) {
        const auto aDigit = index < a.size() ? a[index] : '0';
        const auto bDigit = index < b.size() ? b[index] : '0';
        if (aDigit != bDigit) return aDigit < bDigit ? -direction : direction;
    }
    return 0;
}

extern "C" const void* lyraDecimalFormat(const void* coefficient, int64_t scale) {
    if (!scale) return coefficient;
    lyraRuntime::GcNativeRoots roots(coefficient);
    auto input = text(coefficient);
    bool negative = input.front() == '-';
    auto digits = input.substr(negative);
    std::string output;
    if (scale < 0 || static_cast<uint64_t>(scale) > digits.size() + 6) {
        output.append(input);
        if (scale < 0) output.append("E+").append(std::to_string(uint64_t{0} - static_cast<uint64_t>(scale)));
        else output.append("E-").append(std::to_string(scale));
    } else {
        if (negative) output.push_back('-');
        auto fraction = static_cast<std::size_t>(scale);
        if (fraction < digits.size()) {
            auto boundary = digits.size() - fraction;
            output.append(digits.substr(0, boundary)).push_back('.');
            output.append(digits.substr(boundary));
        } else {
            output.append("0.").append(fraction - digits.size(), '0').append(digits);
        }
    }
    return lyraStringFromBytes(output.data(), output.size());
}
