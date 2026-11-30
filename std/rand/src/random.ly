import std.io.{ByteBuffer, MutableByteView}

extern fn lyraRandomCreate(seed: UInt): ManagedHandle;
extern fn lyraRandomNext(source: ManagedHandle): UInt;
extern fn lyraRandomBelow(source: ManagedHandle, limit: UInt): UInt;
extern fn lyraRandomFill(source: ManagedHandle, destination: ManagedHandle): Int;
extern fn lyraSecureRandomFill(destination: ManagedHandle): Int;
extern fn lyraRandomError(status: Int): String;

/// A buffer conflict or failure to acquire secure random bytes.
pub struct RandomError(
    /// Code identifying the source of the failure.
    pub val code: Int,
) {
    /// Describe why the fill failed.
    pub fn message(): String { lyraRandomError(code) }
}

fn filled(status: Int): Result<Unit, RandomError> {
    if status == 0 { Ok({}) } else { Err(RandomError(status)) }
}

/// A reproducible SplitMix64 sequence for simulation and sampling.
pub class Random {
    val handle: ManagedHandle

    /// Start the reproducible SplitMix64 sequence selected by `seed`.
    pub init(seed: UInt) { this.handle = lyraRandomCreate(seed) }
    /// Advance the generator and return the next 64-bit word.
    pub fn nextUInt(): UInt { lyraRandomNext(handle) }

    /// Uniform sample in `0..<limit`, honoring all 64 bits of the limit.
    pub fn below(limit: UInt): UInt {
        if limit == 0 { throw BoundsError("random limit must be positive") }
        lyraRandomBelow(handle, limit)
    }

    /// Fill with successive words in little-endian order.
    pub fn fill(destination: MutableByteView): Result<Unit, RandomError> {
        filled(lyraRandomFill(handle, destination.nativeHandle()))
    }
}

/// Fill a range from the operating system's secure random source.
pub fn secureFill(destination: MutableByteView): Result<Unit, RandomError> {
    filled(lyraSecureRandomFill(destination.nativeHandle()))
}

/// Allocate `size` bytes and fill them from the operating system's secure random source.
pub fn secureBytes(size: Int): Result<Bytes, Error> {
    val storage = ByteBuffer(size)
    secureFill(storage.writable())?
    Ok(storage.view().snapshot()?)
}
