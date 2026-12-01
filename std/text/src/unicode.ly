extern fn lyraUnicodeVersion(): String;
extern fn lyraUnicodeCategory(scalar: UInt32): Int;
extern fn lyraUnicodeMap(input: String, mode: Int): String;
extern fn lyraUnicodeSimpleCase(input: String, upper: Bool): String;
extern fn lyraUnicodeNextGrapheme(input: String, start: Int): ManagedHandle;
extern fn lyraUnicodeBoundaryByte(span: ManagedHandle): Int;
extern fn lyraUnicodeBoundaryScalars(span: ManagedHandle): Int;

/// Unicode version of the SDK's tables.
pub fn unicodeVersion(): String { lyraUnicodeVersion() }

/// Unicode General Category, using the standard two-letter values.
pub enum UnicodeCategory {
    /// Unassigned code point.
    Cn,
    /// Uppercase letter.
    Lu,
    /// Lowercase letter.
    Ll,
    /// Titlecase letter.
    Lt,
    /// Modifier letter.
    Lm,
    /// Other letter.
    Lo,
    /// Nonspacing mark.
    Mn,
    /// Spacing combining mark.
    Mc,
    /// Enclosing mark.
    Me,
    /// Decimal digit.
    Nd,
    /// Letter number.
    Nl,
    /// Other number.
    No,
    /// Connector punctuation.
    Pc,
    /// Dash punctuation.
    Pd,
    /// Open punctuation.
    Ps,
    /// Close punctuation.
    Pe,
    /// Initial quote punctuation.
    Pi,
    /// Final quote punctuation.
    Pf,
    /// Other punctuation.
    Po,
    /// Math symbol.
    Sm,
    /// Currency symbol.
    Sc,
    /// Modifier symbol.
    Sk,
    /// Other symbol.
    So,
    /// Space separator.
    Zs,
    /// Line separator.
    Zl,
    /// Paragraph separator.
    Zp,
    /// Control character.
    Cc,
    /// Format character.
    Cf,
    /// Surrogate code point, outside the scalar values accepted by `Char`.
    Cs,
    /// Private-use character.
    Co,
}

/// The Unicode General Category of a scalar.
pub fn unicodeCategory(scalar: Char): UnicodeCategory {
    match lyraUnicodeCategory(scalar.codePoint) {
        1 => UnicodeCategory.Lu, 2 => UnicodeCategory.Ll, 3 => UnicodeCategory.Lt,
        4 => UnicodeCategory.Lm, 5 => UnicodeCategory.Lo, 6 => UnicodeCategory.Mn,
        7 => UnicodeCategory.Mc, 8 => UnicodeCategory.Me, 9 => UnicodeCategory.Nd,
        10 => UnicodeCategory.Nl, 11 => UnicodeCategory.No, 12 => UnicodeCategory.Pc,
        13 => UnicodeCategory.Pd, 14 => UnicodeCategory.Ps, 15 => UnicodeCategory.Pe,
        16 => UnicodeCategory.Pi, 17 => UnicodeCategory.Pf, 18 => UnicodeCategory.Po,
        19 => UnicodeCategory.Sm, 20 => UnicodeCategory.Sc, 21 => UnicodeCategory.Sk,
        22 => UnicodeCategory.So, 23 => UnicodeCategory.Zs, 24 => UnicodeCategory.Zl,
        25 => UnicodeCategory.Zp, 26 => UnicodeCategory.Cc, 27 => UnicodeCategory.Cf,
        28 => UnicodeCategory.Cs, 29 => UnicodeCategory.Co, _ => UnicodeCategory.Cn,
    }
}

/// Whether a scalar has the Unicode White_Space binary property.
pub fn isUnicodeWhitespace(scalar: Char): Bool { unicodeWhitespace(scalar.codePoint) }

/// Unicode normalization forms with canonical or compatibility equivalence.
pub enum NormalizationForm {
    /// Canonical decomposition followed by canonical composition.
    Nfc,
    /// Canonical decomposition.
    Nfd,
    /// Compatibility decomposition followed by canonical composition.
    Nfkc,
    /// Compatibility decomposition.
    Nfkd,
}

fn normalForm(form: NormalizationForm): Int { match form { Nfc => 0, Nfd => 1, Nfkc => 2, Nfkd => 3 } }

/// Normalize text, retaining embedded NULs.
pub fn normalize(text: String, form: NormalizationForm = NormalizationForm.Nfc): String {
    lyraUnicodeMap(text, normalForm(form))
}

/// Apply Unicode full default case folding, independent of locale.
pub fn caseFold(text: String): String { lyraUnicodeMap(text, 4) }

/// Apply the Unicode simple uppercase mapping to each scalar.
pub fn simpleUppercase(text: String): String { lyraUnicodeSimpleCase(text, true) }

/// Apply the Unicode simple lowercase mapping to each scalar.
pub fn simpleLowercase(text: String): String { lyraUnicodeSimpleCase(text, false) }

/// One extended grapheme cluster and its half-open Unicode scalar range.
pub struct Grapheme(
    /// Original text of the extended grapheme cluster.
    pub val text: String,
    /// Inclusive start as a zero-based Unicode scalar offset.
    pub val start: Int,
    /// Exclusive end as a zero-based Unicode scalar offset.
    pub val end: Int,
) {}

/// Lazy cursor over the UAX #29 extended grapheme clusters in one string.
pub class GraphemeIterator {
    val source: String
    var byteOffset: Int = 0
    var scalarOffset: Int = 0

    init(source: String) { this.source = source }

    /// Yield the next complete grapheme, with source positions measured in scalars.
    pub fn next(): Grapheme? {
        if byteOffset == source.byteSize { return None }
        val span = lyraUnicodeNextGrapheme(source, byteOffset)
        val endByte = lyraUnicodeBoundaryByte(span)
        val endScalar = scalarOffset + lyraUnicodeBoundaryScalars(span)
        val piece = Grapheme(lyraTextCopyRange(source, byteOffset, endByte), scalarOffset, endScalar)
        byteOffset = endByte
        scalarOffset = endScalar
        Some(piece)
    }
}

/// A reusable lazy view. Iteration starts at the beginning each time.
pub struct Graphemes(val source: String) {
    /// Start an independent grapheme scan at the beginning of the string.
    pub fn iterator(): GraphemeIterator { GraphemeIterator(source) }
}

/// Split the string lazily at extended grapheme boundaries, preserving its text and scalar offsets.
pub fn graphemes(text: String): Graphemes { Graphemes(text) }
