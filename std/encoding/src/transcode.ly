import std.io.{ByteView, MutableByteView}

extern fn lyraEncodingCreate(source: Int, target: Int, decode: Bool, padded: Bool): ManagedHandle;
extern fn lyraEncodingConvert(state: ManagedHandle, source: ManagedHandle, destination: ManagedHandle): ManagedHandle;
extern fn lyraEncodingFinish(state: ManagedHandle, destination: ManagedHandle): ManagedHandle;
extern fn lyraEncodingWhole(source: Int, target: Int, decode: Bool, padded: Bool, input: Bytes): ManagedHandle;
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
}

fn encodingErrorKind(status: Int): EncodingErrorKind {
    match status { 1 => EncodingErrorKind.OutputFull, 2 => EncodingErrorKind.Busy, 3 => EncodingErrorKind.Invalid,
        4 => EncodingErrorKind.Truncated, 5 => EncodingErrorKind.Closed, _ => EncodingErrorKind.Overflow }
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

/// Partial progress and the source byte position when the format is invalid or truncated.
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
        }
        if let Some(offset) = byteOffset { "${detail} at byte ${offset}" } else { detail }
    }
}

fn conversionFailure(result: ManagedHandle, status: Int): CodecFailure {
    val position: Int? = if status == 3 || status == 4 { Some(lyraEncodingOffset(result)) } else { None }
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
    val result = lyraEncodingWhole(unicodeFormat(source), unicodeFormat(target), false, false, input)
    val status = lyraEncodingStatus(result)
    if status == 0 { Ok(lyraEncodingValue(result)) } else { Err(conversionFailure(result, status)) }
}

/// Convert an entire Unicode byte sequence into caller storage.
pub fn transcodeInto(input: ByteView, destination: MutableByteView, source: UnicodeEncoding,
    target: UnicodeEncoding): Result<Int, CodecFailure> {
    transformInto(transcoder(source, target), input, destination)
}
