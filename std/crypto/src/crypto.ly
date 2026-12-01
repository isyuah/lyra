import std.io.{ByteBuffer, MutableByteView}

pub import std.rand.{secureBytes, secureFill}

extern fn lyraCryptoEqual(expected: Bytes, actual: Bytes): Bool;
extern fn lyraCryptoHmac(algorithm: Int, key: Bytes, message: Bytes, output: ManagedHandle): Int;
extern fn lyraCryptoHkdf(algorithm: Int, key: Bytes, salt: Bytes, info: Bytes, output: ManagedHandle): Int;
extern fn lyraCryptoPbkdf2(algorithm: Int, password: Bytes, salt: Bytes, iterations: Int, output: ManagedHandle): Int;
extern fn lyraCryptoScrypt(password: Bytes, salt: Bytes, n: UInt, r: UInt, p: UInt, maxMemory: UInt, output: ManagedHandle): Int;
extern fn lyraCryptoAead(algorithm: Int, seal: Bool, key: Bytes, nonce: Bytes, aad: Bytes, input: Bytes, output: ManagedHandle): Int;
extern fn lyraCryptoDataStatus(result: ManagedHandle): Int;
extern fn lyraCryptoDataValue(result: ManagedHandle): Bytes;

/// A recoverable cryptographic operation failure.
pub enum CryptoErrorKind {
    /// Invalid input data, parameters or algorithm and key combination.
    Invalid,
    /// The destination lacks space for the complete result.
    OutputFull,
    /// Another operation holds an incompatible borrow of the buffer range.
    Busy,
    /// The tag, signature or certificate verification failed.
    Authentication,
    /// The cryptographic provider could not complete the operation.
    Backend,
}

/// A failure associated with a named cryptographic operation.
pub struct CryptoError(
    /// The reason the operation failed.
    pub val kind: CryptoErrorKind,
    /// Name of the failed operation.
    pub val operation: String,
) {
    /// Describe the operation and failure category without including inputs.
    pub fn message(): String {
        val detail = match kind {
            Invalid => "invalid parameters or data", OutputFull => "destination is too small", Busy => "byte range is busy",
            Authentication => "authentication or verification failed", Backend => "cryptographic provider failed",
        }
        "${operation}: ${detail}"
    }
}

fn cryptoError(status: Int, operation: String): CryptoError {
    val kind = match status { 1 => CryptoErrorKind.Invalid, 2 => CryptoErrorKind.OutputFull, 3 => CryptoErrorKind.Busy,
        4 => CryptoErrorKind.Authentication, _ => CryptoErrorKind.Backend }
    CryptoError(kind, operation)
}

fn cryptoStatus(status: Int, operation: String): Result<Unit, CryptoError> {
    if status == 0 { Ok({}) } else { Err(cryptoError(status, operation)) }
}

fn cryptoData(result: ManagedHandle, operation: String): Result<Bytes, CryptoError> {
    val status = lyraCryptoDataStatus(result)
    if status == 0 { Ok(lyraCryptoDataValue(result)) } else { Err(cryptoError(status, operation)) }
}

fn cryptoBytes(buffer: ByteBuffer, operation: String): Result<Bytes, CryptoError> {
    match buffer.view().snapshot() { Ok(value) => Ok(value), Err(_) => Err(CryptoError(CryptoErrorKind.Busy, operation)) }
}

/// Compare two byte sequences in time independent of their contents for equal lengths.
pub fn constantTimeEqual(expected: Bytes, actual: Bytes): Bool { lyraCryptoEqual(expected, actual) }

/// HMAC, HKDF and PBKDF2 digest selection.
pub enum MacDigest {
    /// SHA-256 with a 32-byte digest.
    Sha256,
    /// SHA-384 with a 48-byte digest.
    Sha384,
    /// SHA-512 with a 64-byte digest.
    Sha512,
}

fn macDigestId(algorithm: MacDigest): Int { match algorithm { Sha256 => 0, Sha384 => 1, Sha512 => 2 } }

fn macSize(algorithm: MacDigest): Int { match algorithm { Sha256 => 32, Sha384 => 48, Sha512 => 64 } }

/// Authenticate a message and write the full tag to the destination prefix.
pub fn hmacInto(algorithm: MacDigest, key: Bytes, message: Bytes, destination: MutableByteView): Result<Int, CryptoError> {
    val size = macSize(algorithm)
    if destination.size < size { return Err(CryptoError(CryptoErrorKind.OutputFull, "HMAC")) }
    cryptoStatus(lyraCryptoHmac(macDigestId(algorithm), key, message, destination.slice(0, size).nativeHandle()), "HMAC")?
    Ok(size)
}

/// Return the full HMAC tag.
pub fn hmac(algorithm: MacDigest, key: Bytes, message: Bytes): Result<Bytes, CryptoError> {
    val output = ByteBuffer(macSize(algorithm))
    val _ = hmacInto(algorithm, key, message, output.writable())?
    cryptoBytes(output, "HMAC")
}

/// Verify a complete HMAC tag in constant time for tags of the expected length.
pub fn verifyHmac(algorithm: MacDigest, key: Bytes, message: Bytes, tag: Bytes): Result<Bool, CryptoError> {
    if tag.size != macSize(algorithm) { return Ok(false) }
    Ok(constantTimeEqual(hmac(algorithm, key, message)?, tag))
}

/// RFC 5869 HKDF extract and expand. The destination length selects the output size.
pub fn hkdfInto(algorithm: MacDigest, key: Bytes, salt: Bytes, info: Bytes, destination: MutableByteView): Result<Unit, CryptoError> {
    cryptoStatus(lyraCryptoHkdf(macDigestId(algorithm), key, salt, info, destination.nativeHandle()), "HKDF")
}

/// RFC 5869 extract and expand with a maximum of 255 digest blocks.
pub fn hkdf(algorithm: MacDigest, key: Bytes, salt: Bytes, info: Bytes, size: Int): Result<Bytes, CryptoError> {
    if size < 0 || size > macSize(algorithm) * 255 { return Err(CryptoError(CryptoErrorKind.Invalid, "HKDF")) }
    val output = ByteBuffer(size)
    hkdfInto(algorithm, key, salt, info, output.writable())?
    cryptoBytes(output, "HKDF")
}

/// Derive a password-based key. Supply a protocol-defined salt and iteration count.
/// Run expensive derivations inside `blocking` in asynchronous code.
pub fn pbkdf2Into(algorithm: MacDigest, password: Bytes, salt: Bytes, iterations: Int,
    destination: MutableByteView): Result<Unit, CryptoError> {
    cryptoStatus(lyraCryptoPbkdf2(macDigestId(algorithm), password, salt, iterations, destination.nativeHandle()), "PBKDF2")
}

/// Return a PBKDF2 derived key.
pub fn pbkdf2(algorithm: MacDigest, password: Bytes, salt: Bytes, iterations: Int, size: Int): Result<Bytes, CryptoError> {
    if size <= 0 || size > 2147483647 { return Err(CryptoError(CryptoErrorKind.Invalid, "PBKDF2")) }
    val output = ByteBuffer(size)
    pbkdf2Into(algorithm, password, salt, iterations, output.writable())?
    cryptoBytes(output, "PBKDF2")
}

/// RFC 7914 scrypt work factors and an upper bound on provider memory use.
pub struct ScryptParams(
    /// CPU and memory cost. A power of two greater than one.
    pub val n: UInt,
    /// Positive block-size parameter in units of 128 bytes.
    pub val r: UInt,
    /// Positive parallelization parameter.
    pub val p: UInt,
    /// Upper bound, in bytes, on provider memory use.
    pub val maxMemoryBytes: UInt,
) {}

/// Derive a password-based key with a caller-provided memory budget.
/// Run expensive derivations inside `blocking` in asynchronous code.
pub fn scryptInto(password: Bytes, salt: Bytes, params: ScryptParams, destination: MutableByteView): Result<Unit, CryptoError> {
    cryptoStatus(lyraCryptoScrypt(password, salt, params.n, params.r, params.p, params.maxMemoryBytes, destination.nativeHandle()), "scrypt")
}

/// Return an RFC 7914 scrypt derived key.
pub fn scrypt(password: Bytes, salt: Bytes, params: ScryptParams, size: Int): Result<Bytes, CryptoError> {
    if size <= 0 { return Err(CryptoError(CryptoErrorKind.Invalid, "scrypt")) }
    val output = ByteBuffer(size)
    scryptInto(password, salt, params, output.writable())?
    cryptoBytes(output, "scrypt")
}

/// Authenticated encryption algorithms with a 12-byte nonce and a 16-byte tag.
pub enum AeadAlgorithm {
    /// AES-GCM with a 16-byte key.
    Aes128Gcm,
    /// AES-GCM with a 32-byte key.
    Aes256Gcm,
    /// IETF ChaCha20-Poly1305 with a 32-byte key.
    ChaCha20Poly1305,
}

fn aeadId(algorithm: AeadAlgorithm): Int { match algorithm { Aes128Gcm => 0, Aes256Gcm => 1, ChaCha20Poly1305 => 2 } }

fn aeadSize(input: Bytes, seal: Bool): Result<Int, CryptoError> {
    if !seal && input.size < 16 { return Err(CryptoError(CryptoErrorKind.Authentication, "AEAD open")) }
    val size = if seal { input.size } else { input.size - 16 }
    if size > 2147483647 { return Err(CryptoError(CryptoErrorKind.Invalid, "AEAD")) }
    Ok(if seal { size + 16 } else { size })
}

fn aeadInto(algorithm: AeadAlgorithm, seal: Bool, key: Bytes, nonce: Bytes, input: Bytes, aad: Bytes,
    destination: MutableByteView): Result<Int, CryptoError> {
    val operation = if seal { "AEAD seal" } else { "AEAD open" }
    val size = aeadSize(input, seal)?
    if destination.size < size { return Err(CryptoError(CryptoErrorKind.OutputFull, operation)) }
    cryptoStatus(lyraCryptoAead(aeadId(algorithm), seal, key, nonce, aad, input, destination.slice(0, size).nativeHandle()), operation)?
    Ok(size)
}

/// Seal one message as ciphertext followed by its tag. Use a unique nonce for each key.
pub fn sealInto(algorithm: AeadAlgorithm, key: Bytes, nonce: Bytes, plaintext: Bytes, destination: MutableByteView,
    associatedData: Bytes = b""): Result<Int, CryptoError> {
    aeadInto(algorithm, true, key, nonce, plaintext, associatedData, destination)
}

/// Open a complete message. The destination is changed only after the tag is verified.
pub fn openInto(algorithm: AeadAlgorithm, key: Bytes, nonce: Bytes, sealed: Bytes, destination: MutableByteView,
    associatedData: Bytes = b""): Result<Int, CryptoError> {
    aeadInto(algorithm, false, key, nonce, sealed, associatedData, destination)
}

/// Seal one message as ciphertext followed by its tag.
pub fn seal(algorithm: AeadAlgorithm, key: Bytes, nonce: Bytes, plaintext: Bytes, associatedData: Bytes = b""): Result<Bytes, CryptoError> {
    val buffer = ByteBuffer(aeadSize(plaintext, true)?)
    val _ = sealInto(algorithm, key, nonce, plaintext, buffer.writable(), associatedData)?
    cryptoBytes(buffer, "AEAD seal")
}

/// Authenticate and open one complete message.
pub fn open(algorithm: AeadAlgorithm, key: Bytes, nonce: Bytes, sealed: Bytes, associatedData: Bytes = b""): Result<Bytes, CryptoError> {
    val buffer = ByteBuffer(aeadSize(sealed, false)?)
    val _ = openInto(algorithm, key, nonce, sealed, buffer.writable(), associatedData)?
    cryptoBytes(buffer, "AEAD open")
}
