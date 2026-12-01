extern fn lyraMathPopulationCount(value: UInt): Int;
extern fn lyraMathLeadingZeros(value: UInt): Int;
extern fn lyraMathTrailingZeros(value: UInt): Int;
extern fn lyraMathRotateLeft(value: UInt, count: Int): UInt;
extern fn lyraMathRotateRight(value: UInt, count: Int): UInt;
extern fn lyraMathReverseBytes(value: UInt): UInt;

/// Ratio of a circle's circumference to its diameter.
pub const pi: Float64 = 3.14159265358979323846264338327950288
/// Base of the natural logarithm.
pub const e: Float64 = 2.71828182845904523536028747135266250

/// Square root, including IEEE floating-point exceptional values.
pub extern fn sqrt(value: Float64): Float64;
/// Real cube root.
pub extern fn cbrt(value: Float64): Float64;
/// Raise a floating-point base to a floating-point exponent.
pub extern fn pow(value: Float64, exponent: Float64): Float64;
/// Sine of an angle in radians.
pub extern fn sin(value: Float64): Float64;
/// Cosine of an angle in radians.
pub extern fn cos(value: Float64): Float64;
/// Tangent of an angle in radians.
pub extern fn tan(value: Float64): Float64;
/// Arc sine in radians.
pub extern fn asin(value: Float64): Float64;
/// Arc cosine in radians.
pub extern fn acos(value: Float64): Float64;
/// Arc tangent in radians.
pub extern fn atan(value: Float64): Float64;
/// Angle of `(x, y)` from the positive x-axis, in radians.
pub extern fn atan2(y: Float64, x: Float64): Float64;
/// Hyperbolic sine.
pub extern fn sinh(value: Float64): Float64;
/// Hyperbolic cosine.
pub extern fn cosh(value: Float64): Float64;
/// Hyperbolic tangent.
pub extern fn tanh(value: Float64): Float64;
/// Natural exponential.
pub extern fn exp(value: Float64): Float64;
/// Compute `exp(value) - 1` accurately near zero.
pub extern fn expm1(value: Float64): Float64;
/// Natural logarithm.
pub extern fn log(value: Float64): Float64;
/// Compute `log(1 + value)` accurately near zero.
pub extern fn log1p(value: Float64): Float64;
/// Logarithm to base two.
pub extern fn log2(value: Float64): Float64;
/// Logarithm to base ten.
pub extern fn log10(value: Float64): Float64;
/// Euclidean length with intermediate overflow and underflow avoided.
pub extern fn hypot(x: Float64, y: Float64): Float64;
/// Round to an integer toward negative infinity.
pub extern fn floor(value: Float64): Float64;
/// Round to an integer toward positive infinity.
pub extern fn ceil(value: Float64): Float64;
/// Round to an integer toward zero.
pub extern fn trunc(value: Float64): Float64;
/// Round to the nearest integer, with midpoint ties away from zero.
pub extern fn round(value: Float64): Float64;
/// Compute `x * y + z` with one final rounding.
pub extern fn fma(x: Float64, y: Float64, z: Float64): Float64;
extern fn copysign(magnitude: Float64, sign: Float64): Float64;
extern fn nextafter(value: Float64, target: Float64): Float64;
/// Copy the sign of `sign` onto the magnitude of `magnitude`.
pub fn copySign(magnitude: Float64, sign: Float64): Float64 { copysign(magnitude, sign) }
/// Adjacent representable value in the direction of `target`.
pub fn nextAfter(value: Float64, target: Float64): Float64 { nextafter(value, target) }

/// Number of one bits in a 64-bit word.
pub fn populationCount(value: UInt): Int { lyraMathPopulationCount(value) }
/// Number of leading zero bits, or 64 for zero.
pub fn leadingZeros(value: UInt): Int { lyraMathLeadingZeros(value) }
/// Number of trailing zero bits, or 64 for zero.
pub fn trailingZeros(value: UInt): Int { lyraMathTrailingZeros(value) }
/// Rotate left by `count` modulo 64.
pub fn rotateLeft(value: UInt, count: Int): UInt { lyraMathRotateLeft(value, count) }
/// Rotate right by `count` modulo 64.
pub fn rotateRight(value: UInt, count: Int): UInt { lyraMathRotateRight(value, count) }
/// Reverse the eight bytes of a 64-bit word.
pub fn reverseBytes(value: UInt): UInt { lyraMathReverseBytes(value) }

/// Greatest common divisor, with `gcd(0, 0) == 0`.
pub fn gcd(left: UInt, right: UInt): UInt {
    var a = left
    var b = right
    while b != 0 {
        val remainder = a % b
        a = b
        b = remainder
    }
    a
}

/// A least common multiple, or `None` when it exceeds `UInt`.
pub fn lcm(left: UInt, right: UInt): UInt? {
    if left == 0 || right == 0 { return Some(0) }
    val factor = left / gcd(left, right)
    val maximum: UInt = 18446744073709551615
    if factor > maximum / right { None } else { Some(factor * right) }
}
