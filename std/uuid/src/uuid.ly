import std.io.{ByteBuffer}
import std.rand.{secureFill}
import std.text.{StringOps}

/// A UUID with invalid text syntax or byte length.
pub struct UuidError(
    /// Explanation of the invalid input.
    pub val messageText: String,
) {
    /// Describe the UUID construction error.
    pub fn message(): String { messageText }
}

/// A UUID value stored as the 16 bytes in its standard wire order.
pub struct Uuid(val raw: Bytes) {
    /// Return the 16 immutable bytes in standard wire order.
    pub fn bytes(): Bytes { raw }

    /// Construct a UUID from exactly 16 bytes in standard wire order.
    pub static fn fromBytes(bytes: Bytes): Result<Uuid, UuidError> {
        if bytes.size != 16 { return Err(UuidError("a UUID requires 16 bytes")) }
        Ok(Uuid(bytes))
    }

    /// Parse the hyphenated hexadecimal form, accepting either letter case.
    pub static fn parse(text: String): Result<Uuid, UuidError> {
        val input = text.toBytes()
        val error = UuidError("expected a UUID in 8-4-4-4-12 hexadecimal form")
        if input.size != 36 || input[8] != 45 || input[13] != 45 || input[18] != 45 || input[23] != 45 {
            return Err(error)
        }
        val hex = input.slice(0..<8) + input.slice(9..<13) + input.slice(14..<18) + input.slice(19..<23) + input.slice(24..<36)
        if let Some(ascii) = hex.toString() {
            if let Some(value) = Bytes.fromHex(ascii) { return Uuid.fromBytes(value) }
        }
        Err(error)
    }

    /// Generate a UUID version 4 using the operating system's random source.
    pub static fn v4(): Result<Uuid, Error> {
        val buffer = ByteBuffer(16)
        val destination = buffer.writable()
        secureFill(destination)?
        val version: UInt8 = (buffer.view(6, 7).snapshot()?)[0] & 15 | 64
        val variant: UInt8 = (buffer.view(8, 9).snapshot()?)[0] & 63 | 128
        destination.set(6, version)?
        destination.set(8, variant)?
        Ok(Uuid(buffer.view().snapshot()?))
    }

    /// Format lowercase hexadecimal with `8-4-4-4-12` digit groups.
    pub fn toString(): String {
        val hex = raw.toHex()
        "${hex.substring(0, 8)}-${hex.substring(8, 12)}-${hex.substring(12, 16)}-${hex.substring(16, 20)}-${hex.substring(20, 32)}"
    }
}
