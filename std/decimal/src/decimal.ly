pub import std.math.{RoundingMode}

extern fn lyraDecimalParts(coefficient: String, scale: Int): ManagedHandle;
extern fn lyraDecimalParse(value: String): ManagedHandle;
extern fn lyraDecimalCoefficient(value: ManagedHandle): String;
extern fn lyraDecimalScale(value: ManagedHandle): Int;
extern fn lyraDecimalFormat(coefficient: String, scale: Int): String;
extern fn lyraDecimalCompare(left: String, leftScale: Int, right: String, rightScale: Int): Int;
extern fn lyraBigNumberIsMultipleOf(left: String, leftScale: Int, right: String, rightScale: Int): Int;
extern fn lyraBigNumberDecimal(operation: Int, left: String, leftScale: Int, right: String, rightScale: Int,
    scale: Int, mode: Int): ManagedHandle;
extern fn lyraBigNumberStatus(result: ManagedHandle): Int;
extern fn lyraBigNumberText(result: ManagedHandle): String;
extern fn lyraBigNumberScale(result: ManagedHandle): Int;

/// A decimal parse, resource limit or arithmetic failure.
pub struct DecimalError(
    /// Human-readable explanation of the invalid input.
    pub val detail: String,
) {
    /// Describe the parse or construction error.
    pub fn message(): String { detail }
}

fn roundingId(rounding: RoundingMode): Int {
    match rounding { Exact => 0, TowardZero => 1, Floor => 2, Ceiling => 3, HalfUp => 4, HalfEven => 5, AwayFromZero => 6 }
}

/// An exact decimal with an arbitrary-width signed coefficient and a base-ten scale.
/// The value is `coefficient × 10^(-scale)` and equality preserves the scale.
pub struct Decimal(val digits: String, val places: Int) {
    /// Signed integer digits without redundant leading zeros.
    pub val coefficient: String get() { digits }
    /// Number of decimal places. A negative value scales the coefficient up.
    pub val scale: Int get() { places }

    /// Construct an exact value from signed decimal digits and a scale.
    pub static fn fromParts(coefficient: String, scale: Int): Result<Decimal, DecimalError> {
        unpack(lyraDecimalParts(coefficient, scale))
    }

    /// Parse a signed decimal with an optional scientific exponent, without rounding.
    pub static fn parse(value: String): Result<Decimal, DecimalError> { unpack(lyraDecimalParse(value)) }

    /// Round-trippable decimal text, using exponent notation for large scales.
    pub fn toString(): String { lyraDecimalFormat(coefficient, scale) }

    /// Compare numeric magnitudes without changing the stored scales.
    pub fn compareNumeric(other: Decimal): Int { lyraDecimalCompare(coefficient, scale, other.coefficient, other.scale) }

    /// Whether both values represent the same number, regardless of scale.
    pub fn sameValue(other: Decimal): Bool { compareNumeric(other) == 0 }

    /// Whether division by `divisor` yields an exact integer. A zero divisor or arithmetic limit returns `Err`.
    pub fn isMultipleOf(divisor: Decimal): Result<Bool, DecimalError> {
        match lyraBigNumberIsMultipleOf(coefficient, scale, divisor.coefficient, divisor.scale) {
            0 => Ok(false),
            1 => Ok(true),
            2 => Err(DecimalError("decimal coefficient exceeds the arithmetic limit")),
            3 => Err(DecimalError("decimal division by zero")),
            _ => Err(DecimalError("decimal arithmetic failed")),
        }
    }

    /// Order numerically, then by scale on equal magnitudes, consistent with `==`.
    pub fn compareTo(other: Decimal): Int {
        val order = compareNumeric(other)
        if order == 0 { scale.compareTo(other.scale) } else { order }
    }

    /// Add precisely, keeping the greater scale of the two operands.
    pub fn add(other: Decimal): Result<Decimal, DecimalError> { decimalArithmetic(0, this, other, 0, RoundingMode.Exact) }

    /// Subtract precisely, keeping the greater scale of the two operands.
    pub fn subtract(other: Decimal): Result<Decimal, DecimalError> { decimalArithmetic(1, this, other, 0, RoundingMode.Exact) }

    /// Multiply precisely, with a result scale equal to the sum of the operands' scales.
    pub fn multiply(other: Decimal): Result<Decimal, DecimalError> { decimalArithmetic(2, this, other, 0, RoundingMode.Exact) }

    /// Divide to an explicit target scale using the selected rounding mode.
    pub fn divide(other: Decimal, scale: Int, rounding: RoundingMode = RoundingMode.Exact): Result<Decimal, DecimalError> {
        decimalArithmetic(3, this, other, scale, rounding)
    }

    /// Change the scale, using the selected rounding mode if significant digits would be lost.
    pub fn rescale(scale: Int, rounding: RoundingMode = RoundingMode.Exact): Result<Decimal, DecimalError> {
        divide(Decimal("1", 0), scale, rounding)
    }
}

fn unpack(value: ManagedHandle): Result<Decimal, DecimalError> {
    if value.isNull() { Err(DecimalError("invalid decimal coefficient or scale")) }
    else { Ok(Decimal(lyraDecimalCoefficient(value), lyraDecimalScale(value))) }
}

fn decimalArithmetic(operation: Int, left: Decimal, right: Decimal, scale: Int, rounding: RoundingMode): Result<Decimal, DecimalError> {
    val result = lyraBigNumberDecimal(operation, left.coefficient, left.scale, right.coefficient, right.scale, scale, roundingId(rounding))
    match lyraBigNumberStatus(result) {
        0 => Ok(Decimal(lyraBigNumberText(result), lyraBigNumberScale(result))),
        2 => Err(DecimalError("decimal coefficient or scale exceeds the arithmetic limit")),
        3 => Err(DecimalError("decimal division by zero")),
        4 => Err(DecimalError("decimal result requires rounding")),
        _ => Err(DecimalError("decimal arithmetic failed")),
    }
}
