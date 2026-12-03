import std.io.{ByteView, MutableByteView}
import std.text.{BytesOps}

extern fn lyraEncodingCreate(source: Int, target: Int, decode: Bool, padded: Bool): ManagedHandle;
extern fn lyraEncodingConvert(state: ManagedHandle, source: ManagedHandle, destination: ManagedHandle): ManagedHandle;
extern fn lyraEncodingFinish(state: ManagedHandle, destination: ManagedHandle): ManagedHandle;
extern fn lyraEncodingWhole(source: Int, target: Int, decode: Bool, padded: Bool, input: Bytes): ManagedHandle;
extern fn lyraTextEncodingCreate(source: Int, target: Int): ManagedHandle;
extern fn lyraTextEncodingWhole(source: Int, target: Int, input: Bytes): ManagedHandle;
extern fn lyraEncodingStatus(result: ManagedHandle): Int;
extern fn lyraEncodingConsumed(result: ManagedHandle): Int;
extern fn lyraEncodingProduced(result: ManagedHandle): Int;
extern fn lyraEncodingOffset(result: ManagedHandle): Int;
extern fn lyraEncodingValue(result: ManagedHandle): Bytes;

/// Input/output alphabet for encoded raw bytes.
pub enum RadixAlphabet {
    /// Hexadecimal with two digits per byte. Writes lowercase and accepts either letter case.
    Hex,
    /// RFC 4648 Base32 with the `A` through `Z` and `2` through `7` alphabet.
    Base32,
    /// RFC 4648 Base32hex with the `0` through `9` and `A` through `V` alphabet.
    Base32Hex,
    /// Standard RFC 4648 Base64, using `+` and `/` for values 62 and 63.
    Base64,
    /// URL-safe RFC 4648 Base64, using `-` and `_` for values 62 and 63.
    Base64Url,
    /// Raw ASCII85 using `!` through `u` and the `z` abbreviation for four zero bytes.
    Ascii85,
}

/// Byte order is explicit. BOM scalars are preserved, with no automatic detection or insertion.
pub enum UnicodeEncoding {
    /// Strict UTF-8, using one to four bytes per Unicode scalar.
    Utf8,
    /// UTF-16 with little-endian 16-bit code units.
    Utf16LE,
    /// UTF-16 with big-endian 16-bit code units.
    Utf16BE,
    /// UTF-32 with little-endian 32-bit code units.
    Utf32LE,
    /// UTF-32 with big-endian 32-bit code units.
    Utf32BE,
}

/// Character encodings accepted by the text converter. Unicode byte order is explicit.
pub enum TextEncoding {
    /// UTF-8 with one to four bytes per scalar.
    Utf8,
    /// UTF-16 with little-endian code units.
    Utf16LE,
    /// UTF-16 with big-endian code units.
    Utf16BE,
    /// UTF-32 with little-endian code units.
    Utf32LE,
    /// UTF-32 with big-endian code units.
    Utf32BE,
    /// Windows Western European code page 1252.
    Windows1252,
    /// ISO-8859-1 (Latin-1) for Western European languages.
    Iso8859_1,
    /// ISO-8859-2 (Latin-2) for Central and Eastern European languages.
    Iso8859_2,
    /// ISO-8859-3 (Latin-3), including Maltese and Esperanto.
    Iso8859_3,
    /// ISO-8859-4 (Latin-4) for northern European languages.
    Iso8859_4,
    /// ISO-8859-5 for Cyrillic.
    Iso8859_5,
    /// ISO-8859-6 for Arabic.
    Iso8859_6,
    /// ISO-8859-7 for Greek.
    Iso8859_7,
    /// ISO-8859-8 for Hebrew.
    Iso8859_8,
    /// ISO-8859-9 (Latin-5) for Turkish and Western European languages.
    Iso8859_9,
    /// ISO-8859-10 (Latin-6) for Nordic languages.
    Iso8859_10,
    /// ISO-8859-11 for Thai.
    Iso8859_11,
    /// ISO-8859-13 (Latin-7) for Baltic languages.
    Iso8859_13,
    /// ISO-8859-14 (Latin-8) for Celtic languages.
    Iso8859_14,
    /// ISO-8859-15 (Latin-9) for Western European languages, including the euro sign.
    Iso8859_15,
    /// ISO-8859-16 (Latin-10) for South-Eastern European languages.
    Iso8859_16,
    /// GBK with Windows code page 936 mappings.
    Gbk,
    /// GB 18030-2022, including supplementary scalars.
    Gb18030,
    /// Shift-JIS for JIS X 0201 and JIS X 0208 with ASCII byte values.
    ShiftJis,
    /// EUC-KR for the KS X 1001 repertoire.
    EucKr,
    /// Traditional Chinese Big5.
    Big5,
}

fn radixFormat(alphabet: RadixAlphabet): Int {
    match alphabet { Hex => 0, Base32 => 1, Base32Hex => 2, Base64 => 3, Base64Url => 4, Ascii85 => 5 }
}

fn radixName(alphabet: RadixAlphabet): String {
    match alphabet { Hex => "hexadecimal", Base32 => "base32", Base32Hex => "base32hex",
        Base64 => "base64", Base64Url => "base64url", Ascii85 => "ascii85" }
}

fn unicodeFormat(encoding: UnicodeEncoding): Int {
    match encoding { Utf8 => 6, Utf16LE => 7, Utf16BE => 8, Utf32LE => 9, Utf32BE => 10 }
}

fn textFormat(encoding: TextEncoding): Int {
    match encoding {
        Utf8 => 6, Utf16LE => 7, Utf16BE => 8, Utf32LE => 9, Utf32BE => 10, Windows1252 => 11,
        Iso8859_1 => 12, Iso8859_2 => 13, Iso8859_3 => 14, Iso8859_4 => 15, Iso8859_5 => 16, Iso8859_6 => 17,
        Iso8859_7 => 18, Iso8859_8 => 19, Iso8859_9 => 20, Iso8859_10 => 21, Iso8859_11 => 22, Iso8859_13 => 23,
        Iso8859_14 => 24, Iso8859_15 => 25, Iso8859_16 => 26, Gbk => 27, Gb18030 => 28, ShiftJis => 29, EucKr => 30, Big5 => 31,
    }
}

/// An initial Unicode byte order mark and the length of its byte sequence.
pub struct TextBom(
    /// The Unicode encoding and byte order identified by the mark.
    pub val encoding: TextEncoding,
    /// Number of bytes occupied by the mark at the start of the input.
    pub val byteCount: Int,
) {}

/// Recognize a complete UTF-8, UTF-16 or UTF-32 BOM at the start of `input`.
/// The longest complete match wins. Subsequent conversion preserves the mark unless the caller skips its bytes.
pub fn detectBom(input: Bytes): TextBom? {
    if input.startsWith(b"\xff\xfe\0\0") { Some(TextBom(TextEncoding.Utf32LE, 4)) }
    else if input.startsWith(b"\0\0\xfe\xff") { Some(TextBom(TextEncoding.Utf32BE, 4)) }
    else if input.startsWith(b"\xef\xbb\xbf") { Some(TextBom(TextEncoding.Utf8, 3)) }
    else if input.startsWith(b"\xff\xfe") { Some(TextBom(TextEncoding.Utf16LE, 2)) }
    else if input.startsWith(b"\xfe\xff") { Some(TextBom(TextEncoding.Utf16BE, 2)) }
    else { None }
}

/// A byte conversion or binary encoding failure.
pub enum EncodingErrorKind {
    /// The supplied destination is too small for the requested conversion or write.
    OutputFull,
    /// One of the borrowed byte ranges is already in use by a conflicting operation.
    Busy,
    /// The bytes or a format argument are invalid for the requested operation.
    Invalid,
    /// The source ended before the current encoded value or group was complete.
    Truncated,
    /// The converter has failed or finalization has begun, so it cannot accept more input.
    Closed,
    /// A value or the accumulated input length exceeds the supported range.
    Overflow,
    /// A decoded scalar has no mapping in the target character encoding.
    Unrepresentable,
}

fn encodingErrorKind(status: Int): EncodingErrorKind {
    match status { 1 => EncodingErrorKind.OutputFull, 2 => EncodingErrorKind.Busy, 3 => EncodingErrorKind.Invalid,
        4 => EncodingErrorKind.Truncated, 5 => EncodingErrorKind.Closed, 7 => EncodingErrorKind.Unrepresentable,
        _ => EncodingErrorKind.Overflow }
}

/// Progress made during this conversion, in bytes.
pub struct CodecProgress(
    /// Input bytes accepted by this call, including any incomplete group retained by the converter.
    pub val consumed: Int,
    /// Bytes written at the start of this call's destination range.
    pub val produced: Int,
    /// More destination space is needed for pending output. Resume with the remaining input and a new output range.
    pub val outputFull: Bool,
) {}

/// Partial progress and the source byte position of an invalid, truncated, or unrepresentable value.
pub struct CodecFailure(
    /// The category for programmatic error handling.
    pub val kind: EncodingErrorKind,
    /// Number of source bytes accepted by the failed operation.
    pub val consumed: Int = 0,
    /// Length in bytes of the valid output prefix written before failure.
    pub val produced: Int = 0,
    /// Absolute zero-based offset from the start of the encoded input, when known.
    pub val byteOffset: Int? = None,
) {
    /// Describe the failure and include the source byte position when available.
    pub fn message(): String {
        val detail = match kind {
            OutputFull => "destination is too small", Busy => "byte range is busy", Invalid => "invalid encoding",
            Truncated => "incomplete encoded input", Closed => "converter has finished", Overflow => "value exceeds encoding range",
            Unrepresentable => "character cannot be represented in the target encoding",
        }
        if let Some(offset) = byteOffset { "${detail} at byte ${offset}" } else { detail }
    }
}

fn conversionFailure(result: ManagedHandle, status: Int): CodecFailure {
    val position: Int? = if status == 3 || status == 4 || status == 7 { Some(lyraEncodingOffset(result)) } else { None }
    CodecFailure(encodingErrorKind(status), lyraEncodingConsumed(result), lyraEncodingProduced(result), position)
}

fn conversionProgress(result: ManagedHandle): Result<CodecProgress, CodecFailure> {
    val status = lyraEncodingStatus(result)
    if status < 2 { Ok(CodecProgress(lyraEncodingConsumed(result), lyraEncodingProduced(result), status == 1)) }
    else { Err(conversionFailure(result, status)) }
}

/// Stateful converter retaining at most one incomplete input and output group.
pub class CodecTransform(val handle: ManagedHandle) {
    /// Convert as much input as fits. Advance the source and destination by the reported counts.
    /// When output fills, resume with the remaining source (possibly empty) and new space.
    pub fn convert(source: ByteView, destination: MutableByteView): Result<CodecProgress, CodecFailure> {
        conversionProgress(lyraEncodingConvert(handle, source.nativeHandle(), destination.nativeHandle()))
    }

    /// Validate and write the final group. Continue calling with more output while `outputFull` is true.
    /// A successful finish is idempotent and subsequent input is rejected.
    pub fn finish(destination: MutableByteView): Result<CodecProgress, CodecFailure> {
        conversionProgress(lyraEncodingFinish(handle, destination.nativeHandle()))
    }
}

fn transform(source: Int, target: Int, decode: Bool, padded: Bool): CodecTransform {
    CodecTransform(lyraEncodingCreate(source, target, decode, padded))
}

fn transformInto(converter: CodecTransform, source: ByteView, destination: MutableByteView): Result<Int, CodecFailure> {
    val progress = converter.convert(source, destination)?
    if progress.outputFull {
        return Err(CodecFailure(EncodingErrorKind.OutputFull, progress.consumed, progress.produced))
    }
    match converter.finish(destination.slice(progress.produced, destination.size)) {
        Ok(tail) => {
            val total = progress.produced + tail.produced
            if tail.outputFull { Err(CodecFailure(EncodingErrorKind.OutputFull, progress.consumed, total)) }
            else { Ok(total) }
        },
        Err(error) => Err(CodecFailure(error.kind, progress.consumed, progress.produced + error.produced, error.byteOffset)),
    }
}

/// Byte and streaming forms of the radix codecs. `padded` applies to Base32 and Base64.
pub struct RadixCodec(
    /// The alphabet used for both encoding and decoding.
    pub val alphabet: RadixAlphabet,
    /// For Base32 and Base64 variants, emit and require `=` for incomplete groups when true. When false, padding is omitted and rejected.
    pub val padded: Bool = true,
) {
    /// Encode immutable bytes to ASCII text.
    pub fn encode(bytes: Bytes): String {
        val result = lyraEncodingWhole(radixFormat(alphabet), 0, false, padded, bytes)
        lyraEncodingValue(result).toString().unwrap()
    }

    /// Decode an entire value, reporting the absolute byte offset on malformed input.
    pub fn decode(text: String): Result<Bytes, DecodeError> {
        val result = lyraEncodingWhole(radixFormat(alphabet), 0, true, padded, text.toBytes())
        if lyraEncodingStatus(result) == 0 { Ok(lyraEncodingValue(result)) }
        else { Err(DecodeError(radixName(alphabet), Some(lyraEncodingOffset(result)))) }
    }

    /// Create an independent incremental encoder.
    pub fn encoder(): CodecTransform { transform(radixFormat(alphabet), 0, false, padded) }
    /// Create an independent incremental decoder.
    pub fn decoder(): CodecTransform { transform(radixFormat(alphabet), 0, true, padded) }

    /// Encode into caller storage. On failure check `produced` for the written prefix.
    pub fn encodeInto(source: ByteView, destination: MutableByteView): Result<Int, CodecFailure> {
        transformInto(encoder(), source, destination)
    }

    /// Decode into caller storage and validate the final group.
    pub fn decodeInto(source: ByteView, destination: MutableByteView): Result<Int, CodecFailure> {
        transformInto(decoder(), source, destination)
    }
}

/// Convert strict UTF-8/16/32 without constructing an intermediate String.
pub fn transcoder(source: UnicodeEncoding, target: UnicodeEncoding): CodecTransform {
    transform(unicodeFormat(source), unicodeFormat(target), false, false)
}

/// Convert an entire Unicode byte sequence. Malformed input reports its byte offset.
pub fn transcode(input: Bytes, source: UnicodeEncoding, target: UnicodeEncoding): Result<Bytes, CodecFailure> {
    conversionBytes(lyraEncodingWhole(unicodeFormat(source), unicodeFormat(target), false, false, input))
}

fn conversionBytes(result: ManagedHandle): Result<Bytes, CodecFailure> {
    val status = lyraEncodingStatus(result)
    if status == 0 { Ok(lyraEncodingValue(result)) } else { Err(conversionFailure(result, status)) }
}

/// Convert an entire Unicode byte sequence into caller storage.
pub fn transcodeInto(input: ByteView, destination: MutableByteView, source: UnicodeEncoding,
    target: UnicodeEncoding): Result<Int, CodecFailure> {
    transformInto(transcoder(source, target), input, destination)
}

/// Create an incremental character converter. It preserves any decoded BOM as an ordinary scalar.
pub fn transcoder(source: TextEncoding, target: TextEncoding): CodecTransform {
    CodecTransform(lyraTextEncodingCreate(textFormat(source), textFormat(target)))
}

/// Convert a complete byte sequence. Malformed or unrepresentable characters produce an error with a source byte offset.
pub fn transcode(input: Bytes, source: TextEncoding, target: TextEncoding): Result<Bytes, CodecFailure> {
    conversionBytes(lyraTextEncodingWhole(textFormat(source), textFormat(target), input))
}

/// Convert a complete text byte sequence into caller-provided storage.
pub fn transcodeInto(input: ByteView, destination: MutableByteView, source: TextEncoding,
    target: TextEncoding): Result<Int, CodecFailure> {
    transformInto(transcoder(source, target), input, destination)
}

/// Encode a string using the specified character encoding, without adding a BOM.
pub fn encodeText(text: String, encoding: TextEncoding): Result<Bytes, CodecFailure> {
    transcode(text.toBytes(), TextEncoding.Utf8, encoding)
}

/// Decode bytes in the specified character encoding into a string.
pub fn decodeText(input: Bytes, encoding: TextEncoding): Result<String, CodecFailure> {
    val utf8 = transcode(input, encoding, TextEncoding.Utf8)?
    Ok(utf8.toString().unwrap())
}
