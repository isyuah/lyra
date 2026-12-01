import std.io.{ByteBuffer, ByteView, MutableByteView, TransferFailure}

extern fn lyraHashCreate(algorithm: Int): ManagedHandle;
extern fn lyraHashUpdate(hash: ManagedHandle, source: ManagedHandle): Int;
extern fn lyraHashDigestInto(hash: ManagedHandle, destination: ManagedHandle): Int;
extern fn lyraHashReset(hash: ManagedHandle): Int;

/// A stateful digest that can be used as a synchronous byte writer.
pub trait Digest {
    /// Append input bytes and report accepted progress.
    fn writeSome(source: ByteView): Result<Int, TransferFailure>
    /// Number of bytes required for a complete digest.
    fn digestSize(): Int
    /// Snapshot the current digest into the destination prefix.
    fn digestInto(destination: MutableByteView): Result<Int, Error>
    /// Snapshot the current digest as immutable bytes.
    fn digest(): Result<Bytes, Error>
    /// Start over with the same digest algorithm.
    fn reset(): Result<Unit, Error>
}

/// Cryptographic digest algorithms provided by OpenSSL 3.
pub enum HashAlgorithm {
    /// SHA-224 from the SHA-2 family.
    Sha224,
    /// SHA-256 from the SHA-2 family.
    Sha256,
    /// SHA-384 from the SHA-2 family.
    Sha384,
    /// SHA-512 from the SHA-2 family.
    Sha512,
    /// SHA-512/224 with its own initialization constants and 224-bit output.
    Sha512_224,
    /// SHA-512/256 with its own initialization constants and 256-bit output.
    Sha512_256,
    /// SHA3-224 with 224-bit output.
    Sha3_224,
    /// SHA3-256 with 256-bit output.
    Sha3_256,
    /// SHA3-384 with 384-bit output.
    Sha3_384,
    /// SHA3-512 with 512-bit output.
    Sha3_512,
    /// Unkeyed BLAKE2s with 256-bit output.
    Blake2s256,
    /// Unkeyed BLAKE2b with 512-bit output.
    Blake2b512,
}

fn hashId(algorithm: HashAlgorithm): Int {
    match algorithm {
        Sha224 => 0, Sha256 => 1, Sha384 => 2, Sha512 => 3, Sha512_224 => 4, Sha512_256 => 5,
        Sha3_224 => 6, Sha3_256 => 7, Sha3_384 => 8, Sha3_512 => 9, Blake2s256 => 10, Blake2b512 => 11,
    }
}

fn hashSize(algorithm: HashAlgorithm): Int {
    match algorithm {
        Sha224 | Sha512_224 | Sha3_224 => 28,
        Sha256 | Sha512_256 | Sha3_256 | Blake2s256 => 32,
        Sha384 | Sha3_384 => 48,
        Sha512 | Sha3_512 | Blake2b512 => 64,
    }
}

/// Incremental OpenSSL digest. Each operation observes one consistent state.
pub class Hasher(val handle: ManagedHandle, val size: Int) {
    /// Append the entire borrowed source, or report failure without consuming bytes.
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        match lyraHashUpdate(handle, source.nativeHandle()) {
            0 => Ok(source.size),
            1 => Err(TransferFailure(0, Error("digest input range is busy"))),
            _ => Err(TransferFailure(0, Error("digest update failed"), uncertain: true)),
        }
    }

    /// Append an immutable byte sequence.
    pub fn update(bytes: Bytes): Result<Unit, Error> {
        val _ = writeSome(ByteView.of(bytes))?
        Ok({})
    }

    /// Number of bytes in the selected digest.
    pub fn digestSize(): Int { size }

    /// Snapshot into caller storage. The digest can continue accepting input.
    pub fn digestInto(destination: MutableByteView): Result<Int, Error> {
        if destination.size < size { return Err(Error("digest destination is too small")) }
        match lyraHashDigestInto(handle, destination.slice(0, size).nativeHandle()) {
            0 => Ok(size), 1 => Err(Error("digest output range is busy")), _ => Err(Error("cannot compute digest")),
        }
    }

    /// Take an immutable snapshot of the current digest.
    pub fn digest(): Result<Bytes, Error> { digestBytes(this) }

    /// Discard previous input, retaining the selected algorithm.
    pub fn reset(): Result<Unit, Error> {
        if lyraHashReset(handle) == 0 { Ok({}) } else { Err(Error("cannot reset digest")) }
    }
}

fn digestBytes<D: Digest>(hash: D): Result<Bytes, Error> {
    val storage = ByteBuffer(hash.digestSize())
    val _ = hash.digestInto(storage.writable())?
    Ok(storage.view().snapshot()?)
}

/// Create an incremental digest for the specified algorithm.
pub fn hasher(algorithm: HashAlgorithm): Hasher { Hasher(lyraHashCreate(hashId(algorithm)), hashSize(algorithm)) }

/// Compute the digest of arbitrary bytes in one call.
pub fn digest(algorithm: HashAlgorithm, bytes: Bytes): Result<Bytes, Error> {
    val hash = hasher(algorithm)
    hash.update(bytes)?
    hash.digest()
}

/// Incremental SHA-256 digest with a 32-byte snapshot.
pub class Sha256 {
    val hash: Hasher

    /// Start a new SHA-256 digest with no input.
    pub init() { hash = hasher(HashAlgorithm.Sha256) }
    /// Append a borrowed range and report accepted progress.
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> { hash.writeSome(source) }
    /// Append an immutable byte sequence.
    pub fn update(bytes: Bytes): Result<Unit, Error> { hash.update(bytes) }
    /// Number of bytes in the SHA-256 digest, always 32.
    pub fn digestSize(): Int { 32 }
    /// Snapshot 32 bytes into the destination prefix and keep accepting input.
    pub fn digestInto(destination: MutableByteView): Result<Int, Error> { hash.digestInto(destination) }
    /// Snapshot the current SHA-256 digest as immutable bytes.
    pub fn digest(): Result<Bytes, Error> { hash.digest() }
    /// Discard the accumulated input.
    pub fn reset(): Result<Unit, Error> { hash.reset() }
}

/// Compute the 32-byte SHA-256 digest of a byte sequence.
pub fn sha256(bytes: Bytes): Result<Bytes, Error> { digest(HashAlgorithm.Sha256, bytes) }

/// MD5 digest for legacy wire formats and identifiers.
pub fn legacyMd5(): Hasher { Hasher(lyraHashCreate(12), 16) }

/// SHA-1 digest for legacy wire formats and identifiers.
pub fn legacySha1(): Hasher { Hasher(lyraHashCreate(13), 20) }
