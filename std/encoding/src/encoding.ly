extern fn lyraBase64Encode(bytes: Bytes, url: Bool, padded: Bool): String;
extern fn lyraBase64Decode(text: String, url: Bool, padded: Bool): ManagedHandle;
extern fn lyraBase64Invalid(result: ManagedHandle): Int;
extern fn lyraBase64Value(result: ManagedHandle): Bytes;

/// Select the RFC 4648 regular alphabet or the URL-safe alphabet.
pub enum Base64Alphabet { Standard, UrlSafe }

pub struct DecodeError(pub val format: String, pub val byteOffset: Int?) {
    pub fn message(): String {
        if let Some(offset) = byteOffset { "invalid ${format} at byte ${offset}" }
        else { "invalid ${format}" }
    }
}

pub fn encodeHex(bytes: Bytes): String { bytes.toHex() }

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
