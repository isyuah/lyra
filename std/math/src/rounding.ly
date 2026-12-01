/// How to choose a multiple of a positive step when the input lies between multiples.
pub enum RoundingMode {
    /// Require an exact multiple.
    Exact,
    /// Round toward zero.
    TowardZero,
    /// Round toward negative infinity.
    Floor,
    /// Round toward positive infinity.
    Ceiling,
    /// Round to the nearest multiple, with ties away from zero.
    HalfUp,
    /// Round to the nearest multiple, with ties at the even multiple.
    HalfEven,
    /// Round away from zero whenever the input is inexact.
    AwayFromZero,
}
