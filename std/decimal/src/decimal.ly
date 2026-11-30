extern fn lyraDecimalParts(coefficient: String, scale: Int): ManagedHandle;
extern fn lyraDecimalParse(value: String): ManagedHandle;
extern fn lyraDecimalCoefficient(value: ManagedHandle): String;
extern fn lyraDecimalScale(value: ManagedHandle): Int;
extern fn lyraDecimalFormat(coefficient: String, scale: Int): String;

/// Invalid decimal text or a scale outside the supported integer range.
pub struct DecimalError(
    /// Human-readable explanation of the invalid input.
    pub val detail: String,
) {
    /// Describe the parse or construction error.
    pub fn message(): String { detail }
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
}

fn unpack(value: ManagedHandle): Result<Decimal, DecimalError> {
    if value.isNull() { Err(DecimalError("invalid decimal coefficient or scale")) }
    else { Ok(Decimal(lyraDecimalCoefficient(value), lyraDecimalScale(value))) }
}
