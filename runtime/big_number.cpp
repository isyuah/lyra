#include "managed.h"
#include "strings.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <new>
#include <openssl/bn.h>
#include <string>
#include <string_view>

namespace {

enum Status : int64_t { Ok, Invalid, Limit, DivisionByZero, Inexact, Backend };
enum class Operation : int64_t { Add, Subtract, Multiply, Divide, Remainder, Gcd };
enum class Rounding : int64_t { Exact, TowardZero, Floor, Ceiling, HalfUp, HalfEven, AwayFromZero };
enum class Divisibility : int64_t { No, Yes, Limit, DivisionByZero, Backend };

constexpr std::size_t maxDigits = 65536;
using Integer = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
using Context = std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)>;

struct Result { Status status; const void* coefficient; int64_t scale; };

Result* result(Status status, const void* coefficient = nullptr, int64_t scale = 0) {
    lyraRuntime::GcNativeRoots roots(coefficient);
    return ::new (lyraGcAllocTyped<Result, offsetof(Result, coefficient)>()) Result{status, coefficient, scale};
}

std::string_view text(const void* source) { return {lyraStringBytes(source), lyraStringLength(source)}; }

Status parse(Integer& number, std::string_view source, __int128 zeros = 0) {
    const auto negative = source.starts_with('-');
    if (source.starts_with('+')) source.remove_prefix(1);
    const auto digits = source.substr(negative);
    if (digits.empty() || !std::ranges::all_of(digits, [](char digit) { return digit >= '0' && digit <= '9'; })) return Invalid;
    auto nonzero = digits.find_first_not_of('0');
    if (nonzero == digits.npos) {
        number.reset(BN_new());
        return number ? Ok : Backend;
    }
    const auto significant = digits.substr(nonzero);
    if (significant.size() + zeros > maxDigits) return Limit;
    std::string expanded = negative ? "-" : "";
    expanded.append(significant).append(static_cast<std::size_t>(zeros), '0');
    BIGNUM* native = nullptr;
    const auto consumed = BN_dec2bn(&native, expanded.c_str());
    number.reset(native);
    return consumed == static_cast<int>(expanded.size()) ? Ok : Backend;
}

Result* exportNumber(const BIGNUM* number, int64_t scale) {
    const auto release = [](char* value) { OPENSSL_free(value); };
    std::unique_ptr<char, decltype(release)> digits(BN_bn2dec(number), release);
    if (!digits) return result(Backend);
    const std::string_view text(digits.get());
    if (text.size() - text.starts_with('-') > maxDigits) return result(Limit);
    return result(Ok, lyraStringFromBytes(text.data(), text.size()), scale);
}

Status quotient(BIGNUM* out, const BIGNUM* left, const BIGNUM* right, bool remainder, Rounding rounding, BN_CTX* context) {
    if (BN_is_zero(right)) return DivisionByZero;
    if (remainder) return BN_div(nullptr, out, left, right, context) == 1 ? Ok : Backend;
    Integer leftover(BN_new(), BN_free);
    if (!leftover || BN_div(out, leftover.get(), left, right, context) != 1) return Backend;
    if (BN_is_zero(leftover.get())) return Ok;
    if (rounding == Rounding::Exact) return Inexact;
    const bool negative = BN_is_negative(left) != BN_is_negative(right);
    bool increment = rounding == Rounding::AwayFromZero ||
        (rounding == Rounding::Floor && negative) || (rounding == Rounding::Ceiling && !negative);
    if (rounding == Rounding::HalfUp || rounding == Rounding::HalfEven) {
        if (BN_lshift1(leftover.get(), leftover.get()) != 1) return Backend;
        const auto half = BN_ucmp(leftover.get(), right);
        increment = half > 0 || (half == 0 && (rounding == Rounding::HalfUp || BN_is_odd(out)));
    }
    if (increment && (negative ? BN_sub_word(out, 1) : BN_add_word(out, 1)) != 1) return Backend;
    return Ok;
}

Result* calculate(Operation operation, std::string_view left, std::string_view right,
    __int128 leftZeros, __int128 rightZeros, int64_t scale, Rounding rounding) {
    Integer a(nullptr, BN_free), b(nullptr, BN_free), out(BN_new(), BN_free);
    if (!out) return result(Backend);
    if (const auto status = parse(a, left, leftZeros); status != Ok) return result(status);
    if (const auto status = parse(b, right, rightZeros); status != Ok) return result(status);
    Context context(BN_CTX_new(), BN_CTX_free);
    if (!context) return result(Backend);
    Status status = Backend;
    switch (operation) {
        case Operation::Add: status = BN_add(out.get(), a.get(), b.get()) == 1 ? Ok : Backend; break;
        case Operation::Subtract: status = BN_sub(out.get(), a.get(), b.get()) == 1 ? Ok : Backend; break;
        case Operation::Multiply: status = BN_mul(out.get(), a.get(), b.get(), context.get()) == 1 ? Ok : Backend; break;
        case Operation::Divide: case Operation::Remainder:
            status = quotient(out.get(), a.get(), b.get(), operation == Operation::Remainder, rounding, context.get());
            break;
        case Operation::Gcd: status = BN_gcd(out.get(), a.get(), b.get(), context.get()) == 1 ? Ok : Backend; break;
    }
    return status == Ok ? exportNumber(out.get(), scale) : result(status);
}

Divisibility divisible(std::string_view left, std::string_view right, __int128 shift) {
    if (right == "0") return Divisibility::DivisionByZero;
    if (left == "0") return Divisibility::Yes;
    if (shift < 0) {
        const auto trailing = left.size() - left.find_last_not_of('0') - 1;
        if (-shift > trailing) return Divisibility::No;
        left.remove_suffix(static_cast<std::size_t>(-shift));
        shift = 0;
    }
    Integer a(nullptr, BN_free), b(nullptr, BN_free), out(BN_new(), BN_free);
    Context context(BN_CTX_new(), BN_CTX_free);
    if (!out || !context) return Divisibility::Backend;
    const auto aStatus = parse(a, left);
    const auto bStatus = parse(b, right);
    if (aStatus == Limit || bStatus == Limit) return Divisibility::Limit;
    if (aStatus != Ok || bStatus != Ok) return Divisibility::Backend;
    BN_set_negative(b.get(), 0);
    if (shift) {
        // Multiply by 10^shift modulo the divisor without expanding the decimal coefficient.
        auto power = static_cast<std::uint64_t>(shift);
        std::array<unsigned char, sizeof(power)> bytes;
        for (auto digit = bytes.rbegin(); digit != bytes.rend(); ++digit, power >>= 8) {
            *digit = static_cast<unsigned char>(power);
        }
        Integer exponent(BN_bin2bn(bytes.data(), bytes.size(), nullptr), BN_free);
        Integer ten(BN_new(), BN_free);
        if (!exponent || !ten || BN_set_word(ten.get(), 10) != 1 ||
            BN_mod_exp(out.get(), ten.get(), exponent.get(), b.get(), context.get()) != 1 ||
            BN_mod_mul(out.get(), a.get(), out.get(), b.get(), context.get()) != 1) return Divisibility::Backend;
    } else if (BN_nnmod(out.get(), a.get(), b.get(), context.get()) != 1) {
        return Divisibility::Backend;
    }
    return BN_is_zero(out.get()) ? Divisibility::Yes : Divisibility::No;
}

}

extern "C" Result* lyraBigNumberParse(const void* input) {
    lyraRuntime::GcNativeRoots roots(input);
    Integer number(nullptr, BN_free);
    const auto status = parse(number, text(input));
    return status == Ok ? exportNumber(number.get(), 0) : result(status);
}

extern "C" Result* lyraBigNumberInt(int64_t operation, const void* left, const void* right) {
    lyraRuntime::GcNativeRoots roots(left, right);
    return calculate(static_cast<Operation>(operation), text(left), text(right), 0, 0, 0, Rounding::TowardZero);
}

extern "C" Result* lyraBigNumberDecimal(int64_t op, const void* left, int64_t leftScale, const void* right, int64_t rightScale,
    int64_t scale, int64_t mode) {
    lyraRuntime::GcNativeRoots roots(left, right);
    const auto operation = static_cast<Operation>(op);
    __int128 leftZeros = 0, rightZeros = 0;
    switch (operation) {
        case Operation::Add: case Operation::Subtract:
            scale = std::max(leftScale, rightScale);
            leftZeros = static_cast<__int128>(scale) - leftScale;
            rightZeros = static_cast<__int128>(scale) - rightScale;
            break;
        case Operation::Multiply: {
            const __int128 result = static_cast<__int128>(leftScale) + rightScale;
            if (result < INT64_MIN || result > INT64_MAX) return ::result(Limit);
            scale = static_cast<int64_t>(result);
            break;
        }
        case Operation::Divide: {
            if (text(right) == "0") return result(DivisionByZero);
            if (text(left) == "0") return result(Ok, left, scale);
            const __int128 adjustment = static_cast<__int128>(scale) + rightScale - leftScale;
            if (adjustment >= 0) leftZeros = adjustment;
            else rightZeros = -adjustment;
            break;
        }
        default: return result(Invalid);
    }
    return calculate(operation, text(left), text(right), leftZeros, rightZeros, scale, static_cast<Rounding>(mode));
}

extern "C" int64_t lyraBigNumberStatus(const Result* operation) { return operation->status; }
extern "C" const void* lyraBigNumberText(const Result* operation) { return operation->coefficient; }
extern "C" int64_t lyraBigNumberScale(const Result* operation) { return operation->scale; }

extern "C" int64_t lyraBigNumberIsMultipleOf(const void* left, int64_t leftScale, const void* right, int64_t rightScale) {
    lyraRuntime::GcNativeRoots roots(left, right);
    return static_cast<int64_t>(divisible(text(left), text(right), static_cast<__int128>(rightScale) - leftScale));
}
