import std.encoding.{ByteOrder, writeUInt}
import std.io.{ByteView, MutableByteView, TransferFailure}

extern fn lyraChecksumCreate(algorithm: Int): ManagedHandle;
extern fn lyraChecksumUpdate(checksum: ManagedHandle, input: ManagedHandle): Int;
extern fn lyraChecksumReset(checksum: ManagedHandle): Unit;
extern fn lyraChecksumValue(checksum: ManagedHandle): UInt;

/// Non-cryptographic checksums. Digests use big-endian byte order.
pub enum ChecksumAlgorithm {
    /// CRC-32/ISO-HDLC as used by ZIP and gzip.
    Crc32,
    /// CRC-32C/Castagnoli.
    Crc32C,
    /// CRC-64/ECMA-182.
    Crc64,
    /// Adler-32 as used by zlib.
    Adler32,
    /// XXH64 with seed zero.
    XxHash64,
}

fn checksumId(algorithm: ChecksumAlgorithm): Int {
    match algorithm { Crc32 => 0, Crc32C => 1, Crc64 => 2, Adler32 => 3, XxHash64 => 4 }
}

/// Incremental checksum that also implements the `Writer` and `Digest` contracts.
pub class Checksum {
    val handle: ManagedHandle
    val algorithm: ChecksumAlgorithm

    /// Initialize an empty checksum for the selected algorithm.
    pub init(algorithm: ChecksumAlgorithm) {
        this.algorithm = algorithm
        this.handle = lyraChecksumCreate(checksumId(algorithm))
    }

    /// Append all bytes in the source range or report a busy range.
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if lyraChecksumUpdate(handle, source.nativeHandle()) == 0 { Ok(source.size) }
        else { Err(TransferFailure(0, Error("checksum input range is busy"))) }
    }

    /// Append an immutable byte sequence to the checksum.
    pub fn update(bytes: Bytes): Result<Unit, Error> {
        val _ = writeSome(ByteView.of(bytes))?
        Ok({})
    }

    /// Return the current value without finalizing the checksum.
    pub fn value(): UInt { lyraChecksumValue(handle) }

    /// Number of bytes in the checksum, four or eight depending on the algorithm.
    pub fn digestSize(): Int { match algorithm { Crc64 | XxHash64 => 8, _ => 4 } }

    /// Write the current checksum in big-endian order to the destination prefix.
    pub fn digestInto(destination: MutableByteView): Result<Int, Error> {
        val size = digestSize()
        writeUInt(destination, value(), size, ByteOrder.BigEndian)?
        Ok(size)
    }

    /// Snapshot the current checksum as immutable big-endian bytes.
    pub fn digest(): Result<Bytes, Error> { digestBytes(this) }

    /// Reinitialize the state for the same checksum algorithm.
    pub fn reset(): Result<Unit, Error> { lyraChecksumReset(handle); Ok({}) }
}

/// Compute a non-cryptographic checksum.
pub fn checksum(algorithm: ChecksumAlgorithm, bytes: Bytes): Result<UInt, Error> {
    val check = Checksum(algorithm)
    check.update(bytes)?
    Ok(check.value())
}
