extern fn lyraTextFormatInt(value: Int, radix: Int): String;
extern fn lyraTextFormatUInt(value: UInt, radix: Int): String;
extern fn lyraTextFormatFloat(value: Float64, style: Int, precision: Int): String;

/// Format a signed integer using ASCII digits in base 2–36.
pub fn formatInt(value: Int, radix: Int = 10): String {
    if radix < 2 || radix > 36 { throw BoundsError("integer format radix must be between 2 and 36") }
    lyraTextFormatInt(value, radix)
}

/// Format an unsigned integer using ASCII digits in base 2–36.
pub fn formatUInt(value: UInt, radix: Int = 10): String {
    if radix < 2 || radix > 36 { throw BoundsError("integer format radix must be between 2 and 36") }
    lyraTextFormatUInt(value, radix)
}

/// Select decimal general, fixed or scientific notation.
pub enum FloatStyle {
    /// Let the conversion choose fixed or exponent notation.
    General,
    /// Fixed decimal notation with no exponent.
    Fixed,
    /// Scientific notation with a decimal exponent.
    Scientific,
}

/// Locale-independent formatting. With no precision, emit the shortest round-tripping representation in that style.
/// With precision, fixed and scientific modes count fractional digits and general mode counts significant digits.
pub fn formatFloat(value: Float64, style: FloatStyle = FloatStyle.General, precision: Int? = None): String {
    if let Some(digits) = precision {
        if digits < 0 || digits > 350 { throw BoundsError("float format precision must be between 0 and 350") }
    }
    val mode = match style { General => 0, Fixed => 1, Scientific => 2 }
    lyraTextFormatFloat(value, mode, precision ?? -1)
}
