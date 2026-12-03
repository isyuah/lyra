import std.io.{ByteBuffer, ByteView, IoError, MutableByteView}
import std.rand.{secureFill}
import std.hash.{legacySha1}
import std.json.{JsonCodec, JsonValue, jsonCodec, jsonString}
import std.text.{StringOps}
import std.time.{Clock}

/// A UUID with invalid text syntax or byte length.
pub struct UuidError(
    /// Explanation of the invalid input.
    pub val messageText: String,
) {
    /// Describe the UUID construction error.
    pub fn message(): String { messageText }
}

/// UUID variant selected by the high bits of byte 8.
pub enum UuidVariant {
    /// Legacy NCS variant with a leading `0` bit.
    Ncs,
    /// RFC 9562 variant with leading bits `10`.
    Rfc9562,
    /// Microsoft legacy variant with leading bits `110`.
    Microsoft,
    /// Reserved variant with leading bits `111`.
    Reserved,
}

/// A UUID value stored as the 16 bytes in its standard wire order.
pub struct Uuid(val raw: Bytes) {
    /// Return the 16 immutable bytes in standard wire order.
    pub fn bytes(): Bytes { raw }

    /// Write exactly 16 bytes to the destination prefix in standard wire order.
    pub fn writeTo(destination: MutableByteView): Result<Unit, IoError> { destination.copyFrom(ByteView.of(raw)) }

    /// Read a version nibble when the value has the RFC 9562 variant.
    pub fn version(): UInt8? { if variant() == UuidVariant.Rfc9562 { Some(raw[6] >> 4) } else { None } }

    /// Return the variant encoded in byte 8, including legacy values.
    pub fn variant(): UuidVariant {
        val bits = raw[8]
        if bits & 128 == 0 { UuidVariant.Ncs }
        else if bits & 192 == 128 { UuidVariant.Rfc9562 }
        else if bits & 224 == 192 { UuidVariant.Microsoft }
        else { UuidVariant.Reserved }
    }

    /// The Unix millisecond encoded in a version 7 identifier.
    pub fn unixMilliseconds(): Int? {
        val expected: UInt8? = Some(7)
        if version() != expected { return None }
        var value = 0
        for index in 0..<6 { value = (value << 8) | raw[index] }
        Some(value)
    }

    /// Construct a UUID from exactly 16 bytes in standard wire order.
    pub static fn fromBytes(bytes: Bytes): Result<Uuid, UuidError> {
        if bytes.size != 16 { return Err(UuidError("a UUID requires 16 bytes")) }
        Ok(Uuid(bytes))
    }

    /// Read exactly 16 bytes from a borrowed range, keeping an immutable copy.
    pub static fn fromView(source: ByteView): Result<Uuid, Error> { Ok(Uuid.fromBytes(source.snapshot()?)?) }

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
        secureFill(buffer.writable())?
        finishUuid(buffer, 4)
    }

    /// Create a stable version 5 name-based identifier using SHA-1 and the RFC 4122 namespace order.
    pub static fn v5(namespace: Uuid, name: Bytes): Result<Uuid, Error> {
        val digest = legacySha1()
        digest.update(namespace.bytes())?
        digest.update(name)?
        val bytes = (digest.digest()?).slice(0..<16)
        val buffer = ByteBuffer(16)
        val destination = buffer.writable()
        destination.copyFrom(ByteView.of(bytes))?
        finishUuid(buffer, 5)
    }

    /// Create a version 7 identifier from the current UTC Unix millisecond and secure random bits.
    pub static fn v7(): Result<Uuid, Error> { Uuid.v7At(Clock.now().unixMs()) }

    /// Use the supplied UTC Unix millisecond for the timestamp component.
    pub static fn v7At(milliseconds: Int): Result<Uuid, Error> {
        if milliseconds < 0 || milliseconds > 281474976710655 { return Err(Error("UUIDv7 timestamp is outside its 48-bit range")) }
        val buffer = ByteBuffer(16)
        val destination = buffer.writable()
        secureFill(destination)?
        val timestamp = milliseconds.toUInt64Checked().unwrap()
        for index in 0..<6 {
            val shift = (5 - index) * 8
            destination.set(index, ((timestamp >> shift) & 255).toUInt8Checked().unwrap())?
        }
        finishUuid(buffer, 7)
    }

    /// Format lowercase hexadecimal with `8-4-4-4-12` digit groups.
    pub fn toString(): String {
        val hex = raw.toHex()
        "${hex.substring(0, 8)}-${hex.substring(8, 12)}-${hex.substring(12, 16)}-${hex.substring(16, 20)}-${hex.substring(20, 32)}"
    }
}

fn finishUuid(buffer: ByteBuffer, version: UInt8): Result<Uuid, Error> {
    val destination = buffer.writable()
    val versionByte: UInt8 = (buffer.view(6, 7).snapshot()?)[0] & 15 | (version << 4)
    val variantByte: UInt8 = (buffer.view(8, 9).snapshot()?)[0] & 63 | 128
    destination.set(6, versionByte)?
    destination.set(8, variantByte)?
    Ok(Uuid(buffer.view().snapshot()?))
}

/// JSON string codec using the canonical hyphenated UUID representation.
pub fn jsonCodecUuid(): JsonCodec<Uuid> {
    jsonCodec<Uuid>((value, _) => { Ok(jsonString(value.toString())) }, (node: JsonValue, path: String) => {
        match Uuid.parse(node.readString(path)?) {
            Ok(value) => Ok(value), Err(error) => Err(path + ": " + error.message()),
        }
    })
}
