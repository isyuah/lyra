import std.io.{ByteView, MutableByteView}

extern fn lyraBinaryWrite(output: ManagedHandle, value: UInt, count: Int, little: Bool): Int;
extern fn lyraBinaryRead(input: ManagedHandle, count: Int, little: Bool): ManagedHandle;
extern fn lyraBinaryWriteVarint(output: ManagedHandle, value: UInt): Int;
extern fn lyraBinaryReadVarint(input: ManagedHandle): ManagedHandle;
extern fn lyraBinaryStatus(result: ManagedHandle): Int;
extern fn lyraBinaryValue(result: ManagedHandle): UInt;
extern fn lyraBinarySize(result: ManagedHandle): Int;

/// Byte order of a fixed-width integer.
pub enum ByteOrder {
    /// The most significant byte comes first.
    BigEndian,
    /// The least significant byte comes first.
    LittleEndian,
}

/// Decoded unsigned integer and the number of input bytes it consumed.
pub struct BinaryValue(
    /// The decoded unsigned integer.
    pub val value: UInt,
    /// Number of bytes occupied by this value at the start of the source range.
    pub val consumed: Int,
) {}

fn binaryRead(result: ManagedHandle): Result<BinaryValue, CodecFailure> {
    val status = lyraBinaryStatus(result)
    if status == 0 { Ok(BinaryValue(lyraBinaryValue(result), lyraBinarySize(result))) }
    else { Err(CodecFailure(encodingErrorKind(status))) }
}

/// Read an unsigned integer of width 1, 2, 4 or 8 from the start of the supplied range.
pub fn readUInt(source: ByteView, width: Int, order: ByteOrder): Result<UInt, CodecFailure> {
    Ok((binaryRead(lyraBinaryRead(source.nativeHandle(), width, order == ByteOrder.LittleEndian))?).value)
}

/// Write an unsigned integer of width 1, 2, 4 or 8. Failure leaves the range unchanged.
pub fn writeUInt(destination: MutableByteView, value: UInt, width: Int, order: ByteOrder): Result<Unit, CodecFailure> {
    val status = lyraBinaryWrite(destination.nativeHandle(), value, width, order == ByteOrder.LittleEndian)
    if status == 0 { Ok({}) } else { Err(CodecFailure(encodingErrorKind(status))) }
}

/// Decode one canonical unsigned LEB128 value. Trailing input is left untouched.
pub fn readVarUInt(source: ByteView): Result<BinaryValue, CodecFailure> {
    binaryRead(lyraBinaryReadVarint(source.nativeHandle()))
}

/// Write one canonical unsigned LEB128 value. Failure leaves the range unchanged.
pub fn writeVarUInt(destination: MutableByteView, value: UInt): Result<Int, CodecFailure> {
    val status = lyraBinaryWriteVarint(destination.nativeHandle(), value)
    if status > 0 { Ok(status) } else { Err(CodecFailure(encodingErrorKind(-status))) }
}

/// A decoded zigzag-mapped signed integer.
pub struct SignedBinaryValue(
    /// The signed integer after reversing zigzag encoding.
    pub val value: Int,
    /// Number of bytes occupied by the LEB128 representation in the source range.
    pub val consumed: Int,
) {}

/// Read a signed varint stored using zigzag and unsigned LEB128.
pub fn readVarInt(source: ByteView): Result<SignedBinaryValue, CodecFailure> {
    val decoded = readVarUInt(source)?
    val magnitude = (decoded.value >> 1).toInt64Checked().unwrap()
    Ok(SignedBinaryValue(if (decoded.value & 1) == 0 { magnitude } else { -1 - magnitude }, decoded.consumed))
}

/// Write a signed varint using zigzag and unsigned LEB128.
pub fn writeVarInt(destination: MutableByteView, value: Int): Result<Int, CodecFailure> {
    val magnitude = if value >= 0 { value } else { -(value + 1) }
    val bits = magnitude.toUInt64Checked().unwrap() << 1
    writeVarUInt(destination, if value < 0 { bits | 1 } else { bits })
}
