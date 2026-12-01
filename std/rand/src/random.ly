import std.io.{ByteBuffer, MutableByteView}
import std.collections.{intMap}

extern fn lyraRandomCreate(seed: UInt): ManagedHandle;
extern fn lyraRandomNext(source: ManagedHandle): UInt;
extern fn lyraRandomBelow(source: ManagedHandle, limit: UInt): UInt;
extern fn lyraRandomIntRange(source: ManagedHandle, minimum: Int, maximum: Int): Int;
extern fn lyraRandomFloat64(source: ManagedHandle): Float64;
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

    /// Uniformly sample one word in the half-open unsigned interval `[minimum, maximum)`.
    pub fn range(minimum: UInt, maximum: UInt): UInt {
        if maximum <= minimum { throw BoundsError("random range must be nonempty") }
        minimum + below(maximum - minimum)
    }

    /// Uniformly sample a signed half-open interval, including intervals wider than `Int`.
    pub fn intRange(minimum: Int, maximum: Int): Int {
        if maximum <= minimum { throw BoundsError("random range must be nonempty") }
        lyraRandomIntRange(handle, minimum, maximum)
    }

    /// Return a uniformly distributed binary fraction in `[0.0, 1.0)`.
    pub fn nextFloat64(): Float64 { lyraRandomFloat64(handle) }

    /// Fill with successive words in little-endian order.
    pub fn fill(destination: MutableByteView): Result<Unit, RandomError> {
        filled(lyraRandomFill(handle, destination.nativeHandle()))
    }
}

fn randomIndex(source: Random, count: Int): Int { source.below(count.toUInt64Checked().unwrap()).toInt64Checked().unwrap() }

/// Choose an element by a reproducible random index.
pub fn choose<T>(source: Random, values: List<T>): T? {
    if values.size == 0 { None } else { Some(values[randomIndex(source, values.size)]) }
}

/// Choose an element from a read-only list by a reproducible random index.
pub fn choose<T>(source: Random, values: FrozenList<T>): T? {
    if values.size == 0 { None } else { Some(values[randomIndex(source, values.size)]) }
}

/// Shuffle a list in place with the Fisher-Yates algorithm.
pub fn shuffleInPlace<T>(source: Random, values: List<T>): Unit {
    var index = values.size - 1
    while index > 0 {
        val other = randomIndex(source, index + 1)
        val current = values[index]
        val replacement = values[other]
        values[index] = replacement
        values[other] = current
        index -= 1
    }
}

/// Sample without replacement using a partial Fisher-Yates shuffle.
pub fn sample<T>(source: Random, values: List<T>, count: Int): List<T> {
    if count < 0 || count > values.size { throw BoundsError("sample count is outside the input length") }
    val moved = intMap<Int>()
    val output: List<T> = []
    for index in 0..<count {
        val other = index + randomIndex(source, values.size - index)
        val selected = moved.get(other) ?? other
        if other != index { val _ = moved.put(other, moved.get(index) ?? index) }
        output.add(values[selected])
    }
    output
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
