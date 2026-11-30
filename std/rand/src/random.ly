import std.io.{ByteBuffer, MutableByteView}

extern fn lyraRandomCreate(seed: UInt): ManagedHandle;
extern fn lyraRandomNext(source: ManagedHandle): UInt;
extern fn lyraRandomBelow(source: ManagedHandle, limit: UInt): UInt;
extern fn lyraRandomFill(source: ManagedHandle, destination: ManagedHandle): Int;
extern fn lyraSecureRandomFill(destination: ManagedHandle): Int;
extern fn lyraRandomError(status: Int): String;

pub struct RandomError(pub val code: Int) {
    pub fn message(): String { lyraRandomError(code) }
}

fn filled(status: Int): Result<Unit, RandomError> {
    if status == 0 { Ok({}) } else { Err(RandomError(status)) }
}

/// A reproducible SplitMix64 sequence for simulation and sampling.
pub class Random {
    val handle: ManagedHandle

    pub init(seed: UInt) { this.handle = lyraRandomCreate(seed) }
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

pub fn secureBytes(size: Int): Result<Bytes, Error> {
    val storage = ByteBuffer(size)
    secureFill(storage.writable())?
    Ok(storage.view().snapshot()?)
}
