import std.io.{ByteView, TransferFailure}

extern fn lyraSha256Create(): ManagedHandle;
extern fn lyraSha256Update(hash: ManagedHandle, input: ManagedHandle): Int;
extern fn lyraSha256Digest(hash: ManagedHandle): ManagedHandle;
extern fn lyraSha256Ok(hash: ManagedHandle): Bool;
extern fn lyraSha256Bytes(hash: ManagedHandle): Bytes;

/// Incremental SHA-256 digest. `digest()` takes a snapshot of the current state.
pub class Sha256 {
    val handle: ManagedHandle

    /// Start an empty SHA-256 digest.
    pub init() { handle = lyraSha256Create() }

    /// Add bytes from a borrowed range through the `Writer` contract.
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        match lyraSha256Update(handle, source.nativeHandle()) {
            0 => Ok(source.size),
            1 => Err(TransferFailure(0, Error("SHA-256 input range is busy"))),
            _ => Err(TransferFailure(0, Error("SHA-256 update failed"), uncertain: true)),
        }
    }

    /// Append an immutable byte sequence to the digest state.
    pub fn update(bytes: Bytes): Result<Unit, Error> {
        val _ = writeSome(ByteView.of(bytes))?
        Ok({})
    }

    /// Return the current 32-byte digest. The same state can accept further input.
    pub fn digest(): Result<Bytes, Error> {
        val result = lyraSha256Digest(handle)
        if lyraSha256Ok(result) { Ok(lyraSha256Bytes(result)) } else { Err(Error("cannot compute SHA-256")) }
    }
}

/// Compute the 32-byte SHA-256 digest of a byte sequence.
pub fn sha256(bytes: Bytes): Result<Bytes, Error> {
    val hash = Sha256()
    hash.update(bytes)?
    hash.digest()
}
