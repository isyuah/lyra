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
pub fn encodeHex(bytes: Bytes): String { RadixCodec(RadixAlphabet.Hex).encode(bytes) }

/// Decode pairs of hexadecimal digits, accepting upper and lower case.
pub fn decodeHex(text: String): Result<Bytes, DecodeError> { RadixCodec(RadixAlphabet.Hex).decode(text) }

/// Encode raw bytes. The alphabet and padding policy are independent.
pub fn encodeBase64(bytes: Bytes, alphabet: Base64Alphabet = Base64Alphabet.Standard, padded: Bool = true): String {
    base64Codec(alphabet, padded).encode(bytes)
}

/// Decode canonical Base64, with strictly checked padding and unused bits.
pub fn decodeBase64(text: String, alphabet: Base64Alphabet = Base64Alphabet.Standard, padded: Bool = true): Result<Bytes, DecodeError> {
    base64Codec(alphabet, padded).decode(text)
}

fn base64Codec(alphabet: Base64Alphabet, padded: Bool): RadixCodec {
    RadixCodec(if alphabet == Base64Alphabet.UrlSafe { RadixAlphabet.Base64Url } else { RadixAlphabet.Base64 }, padded)
}

/// A reusable RFC 4648 Base32 codec. Set `hex` to select the extended Hex alphabet.
pub struct Base32(
    /// Use the RFC 4648 Base32hex alphabet when true, or the standard Base32 alphabet otherwise.
    pub val hex: Bool = false,
    /// Emit `=` padding and require it for incomplete groups when decoding. When false, padding is omitted and rejected.
    pub val padded: Bool = true,
) {
    /// Encode bytes using the selected uppercase alphabet.
    pub fn encode(bytes: Bytes): String { base32Codec(hex, padded).encode(bytes) }
    /// Decode canonical Base32 in the selected alphabet.
    pub fn decode(text: String): Result<Bytes, DecodeError> { base32Codec(hex, padded).decode(text) }
}

fn base32Codec(hex: Bool, padded: Bool): RadixCodec {
    RadixCodec(if hex { RadixAlphabet.Base32Hex } else { RadixAlphabet.Base32 }, padded)
}

/// Encode bytes using RFC 4648 Base32 or Base32hex.
pub fn encodeBase32(bytes: Bytes, hex: Bool = false, padded: Bool = true): String { base32Codec(hex, padded).encode(bytes) }

/// Decode RFC 4648 Base32 or Base32hex with canonical unused bits.
pub fn decodeBase32(text: String, hex: Bool = false, padded: Bool = true): Result<Bytes, DecodeError> {
    base32Codec(hex, padded).decode(text)
}

/// Encode raw ASCII85 with the `z` abbreviation for four zero bytes.
pub fn encodeAscii85(bytes: Bytes): String { RadixCodec(RadixAlphabet.Ascii85).encode(bytes) }

/// Decode raw ASCII85. ASCII whitespace is allowed between symbols.
pub fn decodeAscii85(text: String): Result<Bytes, DecodeError> { RadixCodec(RadixAlphabet.Ascii85).decode(text) }
