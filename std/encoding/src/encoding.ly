extern fn lyraBase64Encode(bytes: Bytes, url: Bool, padded: Bool): String;
extern fn lyraBase64Decode(text: String, url: Bool, padded: Bool): ManagedHandle;
extern fn lyraBase64Invalid(result: ManagedHandle): Int;
extern fn lyraBase64Value(result: ManagedHandle): Bytes;

/// Select the RFC 4648 regular alphabet or the URL-safe alphabet.
pub enum Base64Alphabet {
    /// Uses `+` and `/` for the last two symbols.
    Standard,
    /// Uses `-` and `_` for the last two symbols.
    UrlSafe,
}

/// Invalid encoded text, with a byte position when the decoder provides one.
pub struct DecodeError(
    /// Name of the encoding being decoded.
    pub val format: String,
    /// Zero-based byte offset of the first detected error, if available.
    pub val byteOffset: Int?,
) {
    /// Describe the bad encoding and its position when known.
    pub fn message(): String {
        if let Some(offset) = byteOffset { "invalid ${format} at byte ${offset}" }
        else { "invalid ${format}" }
    }
}

/// A text encoding for arbitrary bytes.
pub trait Encoding {
    /// Encode arbitrary bytes as text.
    fn encode(bytes: Bytes): String
    /// Validate and decode text in this encoding.
    fn decode(text: String): Result<Bytes, DecodeError>
}

/// Hexadecimal encoding, with two digits per byte.
pub struct Hex() {
    /// Encode as lowercase hexadecimal.
    pub fn encode(bytes: Bytes): String { encodeHex(bytes) }
    /// Read hexadecimal digits in either case.
    pub fn decode(text: String): Result<Bytes, DecodeError> { decodeHex(text) }
}

/// A reusable RFC 4648 codec with independent alphabet and padding settings.
pub struct Base64(
    /// Alphabet used for both encoding and decoding.
    pub val alphabet: Base64Alphabet = Base64Alphabet.Standard,
    /// Require canonical `=` padding when enabled, and omit it when disabled.
    pub val padded: Bool = true,
) {
    /// Encode using the configured alphabet and padding policy.
    pub fn encode(bytes: Bytes): String { encodeBase64(bytes, alphabet, padded) }
    /// Decode canonical input using the configured alphabet and padding policy.
    pub fn decode(text: String): Result<Bytes, DecodeError> { decodeBase64(text, alphabet, padded) }
}

/// Encode each byte as two lowercase hexadecimal digits.
pub fn encodeHex(bytes: Bytes): String { bytes.toHex() }

/// Decode pairs of hexadecimal digits, accepting upper and lower case.
pub fn decodeHex(text: String): Result<Bytes, DecodeError> {
    match Bytes.fromHex(text) {
        Some(bytes) => Ok(bytes),
        None => Err(DecodeError("hexadecimal", None)),
    }
}

/// Encode raw bytes. The alphabet and padding policy are independent.
pub fn encodeBase64(bytes: Bytes, alphabet: Base64Alphabet = Base64Alphabet.Standard, padded: Bool = true): String {
    lyraBase64Encode(bytes, alphabet == Base64Alphabet.UrlSafe, padded)
}

/// Decode canonical Base64, with strictly checked padding and unused bits.
pub fn decodeBase64(text: String, alphabet: Base64Alphabet = Base64Alphabet.Standard, padded: Bool = true): Result<Bytes, DecodeError> {
    val result = lyraBase64Decode(text, alphabet == Base64Alphabet.UrlSafe, padded)
    val invalid = lyraBase64Invalid(result)
    if invalid < 0 { Ok(lyraBase64Value(result)) }
    else { Err(DecodeError("base64", Some(invalid))) }
}
