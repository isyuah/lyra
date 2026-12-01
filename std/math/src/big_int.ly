extern fn lyraBigNumberParse(input: String): ManagedHandle;
extern fn lyraBigNumberInt(operation: Int, left: String, right: String): ManagedHandle;
extern fn lyraBigNumberStatus(result: ManagedHandle): Int;
extern fn lyraBigNumberText(result: ManagedHandle): String;
extern fn lyraDecimalCompare(left: String, leftScale: Int, right: String, rightScale: Int): Int;

/// Invalid integer text, a value beyond the arithmetic budget or a failed operation.
pub enum BigIntError {
    /// The input is not a decimal integer.
    Invalid,
    /// The input or result exceeds the digit budget.
    Limit,
    /// The divisor is zero.
    DivisionByZero,
    /// The arithmetic provider could not complete the operation.
    Backend;

    /// Describe why parsing or arithmetic failed.
    pub fn message(): String {
        match this { Invalid => "invalid decimal integer", Limit => "BigInt exceeds 65536 decimal digits",
            DivisionByZero => "BigInt division by zero", Backend => "BigInt arithmetic failed" }
    }
}

fn integerResult(result: ManagedHandle): Result<BigInt, BigIntError> {
    match lyraBigNumberStatus(result) {
        0 => Ok(BigInt(lyraBigNumberText(result))), 1 => Err(BigIntError.Invalid), 2 => Err(BigIntError.Limit),
        3 => Err(BigIntError.DivisionByZero), _ => Err(BigIntError.Backend),
    }
}

/// Signed arbitrary-precision integer with a 65536-digit arithmetic limit.
pub struct BigInt(val digits: String) {
    /// Parse a decimal integer with an optional sign, canonicalizing leading zeros.
    pub static fn parse(input: String): Result<BigInt, BigIntError> { integerResult(lyraBigNumberParse(input)) }

    /// Convert exactly from a machine integer.
    pub static fn fromInt(value: Int): BigInt { BigInt(value.toString()) }

    /// Convert exactly from an unsigned machine integer.
    pub static fn fromUInt(value: UInt): BigInt { BigInt(value.toString()) }

    /// Canonical base-ten digits, with a minus sign for negative values.
    pub fn toString(): String { digits }

    /// Numeric total ordering.
    pub fn compareTo(other: BigInt): Int { lyraDecimalCompare(digits, 0, other.digits, 0) }

    /// Return the exact sum within the digit budget.
    pub fn add(other: BigInt): Result<BigInt, BigIntError> { integerResult(lyraBigNumberInt(0, digits, other.digits)) }
    /// Subtract `other` from this value, within the digit budget.
    pub fn subtract(other: BigInt): Result<BigInt, BigIntError> { integerResult(lyraBigNumberInt(1, digits, other.digits)) }
    /// Return the exact product within the digit budget.
    pub fn multiply(other: BigInt): Result<BigInt, BigIntError> { integerResult(lyraBigNumberInt(2, digits, other.digits)) }
    /// Quotient rounded toward zero.
    pub fn divide(other: BigInt): Result<BigInt, BigIntError> { integerResult(lyraBigNumberInt(3, digits, other.digits)) }
    /// Remainder with the sign of the dividend if nonzero.
    pub fn remainder(other: BigInt): Result<BigInt, BigIntError> { integerResult(lyraBigNumberInt(4, digits, other.digits)) }
    /// Greatest common divisor, always nonnegative.
    pub fn gcd(other: BigInt): Result<BigInt, BigIntError> { integerResult(lyraBigNumberInt(5, digits, other.digits)) }
}
