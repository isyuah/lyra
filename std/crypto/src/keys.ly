import std.encoding.{PemBlock, decodePem, encodePem}

extern fn lyraCryptoRawKey(algorithm: Int, privateKey: Bool, input: Bytes): ManagedHandle;
extern fn lyraCryptoGenerateKey(algorithm: Int, rsaBits: Int): ManagedHandle;
extern fn lyraCryptoDecodeKey(privateKey: Bool, input: Bytes): ManagedHandle;
extern fn lyraCryptoEncodeKey(key: ManagedHandle, privateKey: Bool): ManagedHandle;
extern fn lyraCryptoDecodePkcs1Key(privateKey: Bool, input: Bytes): ManagedHandle;
extern fn lyraCryptoEncodePkcs1Key(key: ManagedHandle, privateKey: Bool): ManagedHandle;
extern fn lyraCryptoRawPublicKey(key: ManagedHandle): ManagedHandle;
extern fn lyraCryptoKeyType(key: ManagedHandle): Int;
extern fn lyraCryptoSign(key: ManagedHandle, algorithm: Int, message: Bytes): ManagedHandle;
extern fn lyraCryptoVerify(key: ManagedHandle, algorithm: Int, message: Bytes, signature: Bytes): Int;
extern fn lyraCryptoX25519(secret: ManagedHandle, peer: ManagedHandle): ManagedHandle;

/// Supported asymmetric key types.
pub enum KeyAlgorithm {
    /// Ed25519 signing and verification keys.
    Ed25519,
    /// X25519 key agreement keys.
    X25519,
    /// RSA keys for PKCS#1 v1.5 and RSA-PSS. Restricted RSA-PSS keys support only PSS.
    Rsa,
    /// ECDSA keys on NIST P-256.
    EcdsaP256,
    /// ECDSA keys on NIST P-384.
    EcdsaP384,
    /// ECDSA keys on NIST P-521.
    EcdsaP521,
}

fn keyAlgorithmId(algorithm: KeyAlgorithm): Int {
    match algorithm { Ed25519 => 0, X25519 => 1, Rsa => 2, EcdsaP256 => 3, EcdsaP384 => 4, EcdsaP521 => 5 }
}

fn keyType(key: ManagedHandle): KeyAlgorithm {
    match lyraCryptoKeyType(key) { 0 => KeyAlgorithm.Ed25519, 1 => KeyAlgorithm.X25519, 2 => KeyAlgorithm.Rsa,
        3 => KeyAlgorithm.EcdsaP256, 4 => KeyAlgorithm.EcdsaP384, _ => KeyAlgorithm.EcdsaP521 }
}

/// RFC 8032 Ed25519 and SHA-2 based RSA and ECDSA signatures.
/// RSA-PSS uses a salt the length of the digest and MGF1 with the same digest.
/// ECDSA signatures are ASN.1 DER and require the corresponding curve.
pub enum SignatureAlgorithm {
    /// Ed25519 over the complete message.
    Ed25519,
    /// RSA-PSS with SHA-256 and a 32-byte salt.
    RsaPssSha256,
    /// RSA-PSS with SHA-384 and a 48-byte salt.
    RsaPssSha384,
    /// RSA-PSS with SHA-512 and a 64-byte salt.
    RsaPssSha512,
    /// ECDSA on P-256 with SHA-256.
    EcdsaP256Sha256,
    /// ECDSA on P-384 with SHA-384.
    EcdsaP384Sha384,
    /// ECDSA on P-521 with SHA-512.
    EcdsaP521Sha512,
    /// RSASSA-PKCS1-v1_5 with SHA-256 (JWS RS256).
    RsaPkcs1Sha256,
    /// RSASSA-PKCS1-v1_5 with SHA-384 (JWS RS384).
    RsaPkcs1Sha384,
    /// RSASSA-PKCS1-v1_5 with SHA-512 (JWS RS512).
    RsaPkcs1Sha512,
}

fn signatureId(algorithm: SignatureAlgorithm): Int {
    match algorithm { Ed25519 => 0, RsaPssSha256 => 1, RsaPssSha384 => 2, RsaPssSha512 => 3,
        EcdsaP256Sha256 => 4, EcdsaP384Sha384 => 5, EcdsaP521Sha512 => 6,
        RsaPkcs1Sha256 => 7, RsaPkcs1Sha384 => 8, RsaPkcs1Sha512 => 9 }
}

fn readPemBlock(input: String, operation: String): Result<PemBlock, CryptoError> {
    match decodePem(input) {
        Ok(block) => Ok(block),
        Err(_) => Err(CryptoError(CryptoErrorKind.Invalid, operation)),
    }
}

fn writePemKey(bytes: Bytes, label: String): Result<String, CryptoError> {
    match encodePem(PemBlock(label, bytes)) {
        Ok(text) => Ok(text), Err(_) => Err(CryptoError(CryptoErrorKind.Invalid, "PEM " + label)),
    }
}

fn checkedPublicKey(handle: ManagedHandle, operation: String): Result<PublicKey, CryptoError> {
    if handle.isNull() { Err(CryptoError(CryptoErrorKind.Invalid, operation)) }
    else { Ok(PublicKey(handle)) }
}

/// An immutable public key suitable for verification or X25519 agreement.
pub class PublicKey(val keyHandle: ManagedHandle) {
    /// Decode exactly one DER SubjectPublicKeyInfo value.
    pub static fn fromDer(input: Bytes): Result<PublicKey, CryptoError> {
        checkedPublicKey(lyraCryptoDecodeKey(false, input), "public key DER")
    }

    /// Decode exactly one PKCS#1 DER RSAPublicKey value.
    pub static fn fromPkcs1Der(input: Bytes): Result<PublicKey, CryptoError> {
        checkedPublicKey(lyraCryptoDecodePkcs1Key(false, input), "PKCS#1 public key DER")
    }

    /// Decode a `PUBLIC KEY` (SPKI) or `RSA PUBLIC KEY` (PKCS#1) PEM block.
    pub static fn fromPem(input: String): Result<PublicKey, CryptoError> {
        val operation = "PEM PUBLIC KEY"
        val block = readPemBlock(input, operation)?
        match block.label {
            "PUBLIC KEY" => PublicKey.fromDer(block.bytes),
            "RSA PUBLIC KEY" => PublicKey.fromPkcs1Der(block.bytes),
            _ => Err(CryptoError(CryptoErrorKind.Invalid, operation)),
        }
    }

    /// Read a 32-byte Ed25519 or X25519 public key.
    pub static fn fromRaw(algorithm: KeyAlgorithm, input: Bytes): Result<PublicKey, CryptoError> {
        checkedPublicKey(lyraCryptoRawKey(keyAlgorithmId(algorithm), false, input), "raw public key")
    }

    /// Report the public key algorithm, including the curve for ECDSA.
    pub fn algorithm(): KeyAlgorithm { keyType(keyHandle) }
    /// Encode the key as a DER SubjectPublicKeyInfo value.
    pub fn toDer(): Result<Bytes, CryptoError> { cryptoData(lyraCryptoEncodeKey(keyHandle, false), "public key DER") }
    /// Encode the key as a `PUBLIC KEY` PEM block.
    pub fn toPem(): Result<String, CryptoError> { writePemKey(toDer()?, "PUBLIC KEY") }
    /// Encode an unrestricted RSA public key as a PKCS#1 DER RSAPublicKey value.
    pub fn toPkcs1Der(): Result<Bytes, CryptoError> {
        cryptoData(lyraCryptoEncodePkcs1Key(keyHandle, false), "PKCS#1 public key DER")
    }
    /// Encode an unrestricted RSA public key as an `RSA PUBLIC KEY` PEM block.
    pub fn toPkcs1Pem(): Result<String, CryptoError> { writePemKey(toPkcs1Der()?, "RSA PUBLIC KEY") }
    /// Return the 32-byte representation of an Ed25519 or X25519 public key.
    pub fn toRaw(): Result<Bytes, CryptoError> { cryptoData(lyraCryptoRawPublicKey(keyHandle), "raw public key") }

    /// Check a signature made over the full message. Mismatches return `false`.
    pub fn verify(algorithm: SignatureAlgorithm, message: Bytes, signature: Bytes): Result<Bool, CryptoError> {
        val status = lyraCryptoVerify(keyHandle, signatureId(algorithm), message, signature)
        if status == 0 { Ok(true) }
        else if status == 4 { Ok(false) }
        else { Err(cryptoError(status, "signature verification")) }
    }
}

fn privateKey(handle: ManagedHandle, operation: String): Result<PrivateKey, CryptoError> {
    if handle.isNull() { Err(CryptoError(CryptoErrorKind.Invalid, operation)) }
    else { Ok(PrivateKey(handle)) }
}

/// An immutable private key held by the native provider.
pub class PrivateKey(val keyHandle: ManagedHandle) {
    /// Generate a key. RSA accepts 2048 through 8192 bits and defaults to 3072.
    /// Run expensive key generation inside `blocking` in asynchronous code.
    pub static fn generate(algorithm: KeyAlgorithm, rsaBits: Int = 3072): Result<PrivateKey, CryptoError> {
        if algorithm == KeyAlgorithm.Rsa && (rsaBits < 2048 || rsaBits > 8192) {
            return Err(CryptoError(CryptoErrorKind.Invalid, "key generation"))
        }
        val handle = lyraCryptoGenerateKey(keyAlgorithmId(algorithm), rsaBits)
        if handle.isNull() { Err(CryptoError(CryptoErrorKind.Backend, "key generation")) }
        else { Ok(PrivateKey(handle)) }
    }

    /// Decode exactly one unencrypted DER PKCS#8 private key.
    pub static fn fromDer(input: Bytes): Result<PrivateKey, CryptoError> {
        privateKey(lyraCryptoDecodeKey(true, input), "private key DER")
    }

    /// Decode exactly one unencrypted PKCS#1 DER RSAPrivateKey value.
    pub static fn fromPkcs1Der(input: Bytes): Result<PrivateKey, CryptoError> {
        privateKey(lyraCryptoDecodePkcs1Key(true, input), "PKCS#1 private key DER")
    }

    /// Decode an unencrypted `PRIVATE KEY` (PKCS#8) or `RSA PRIVATE KEY` (PKCS#1) PEM block.
    pub static fn fromPem(input: String): Result<PrivateKey, CryptoError> {
        val operation = "PEM PRIVATE KEY"
        val block = readPemBlock(input, operation)?
        match block.label {
            "PRIVATE KEY" => PrivateKey.fromDer(block.bytes),
            "RSA PRIVATE KEY" => PrivateKey.fromPkcs1Der(block.bytes),
            _ => Err(CryptoError(CryptoErrorKind.Invalid, operation)),
        }
    }

    /// Import a 32-byte Ed25519 seed or X25519 private key.
    pub static fn fromRaw(algorithm: KeyAlgorithm, input: Bytes): Result<PrivateKey, CryptoError> {
        privateKey(lyraCryptoRawKey(keyAlgorithmId(algorithm), true, input), "raw private key")
    }

    /// Report the private key algorithm, including the curve for ECDSA.
    pub fn algorithm(): KeyAlgorithm { keyType(keyHandle) }
    /// Copy the key into unencrypted PKCS#8 DER. Treat the returned bytes as private material.
    pub fn toDer(): Result<Bytes, CryptoError> { cryptoData(lyraCryptoEncodeKey(keyHandle, true), "private key DER") }
    /// Copy the key into an unencrypted `PRIVATE KEY` PEM block.
    pub fn toPem(): Result<String, CryptoError> { writePemKey(toDer()?, "PRIVATE KEY") }
    /// Encode an unrestricted RSA private key as unencrypted PKCS#1 DER. Treat the returned bytes as private material.
    pub fn toPkcs1Der(): Result<Bytes, CryptoError> {
        cryptoData(lyraCryptoEncodePkcs1Key(keyHandle, true), "PKCS#1 private key DER")
    }
    /// Encode an unrestricted RSA private key as an unencrypted `RSA PRIVATE KEY` PEM block.
    pub fn toPkcs1Pem(): Result<String, CryptoError> { writePemKey(toPkcs1Der()?, "RSA PRIVATE KEY") }
    /// Obtain a separate handle containing only the public key.
    pub fn publicKey(): Result<PublicKey, CryptoError> {
        PublicKey.fromDer(cryptoData(lyraCryptoEncodeKey(keyHandle, false), "public key DER")?)
    }

    /// Sign a complete message with the selected algorithm.
    pub fn sign(algorithm: SignatureAlgorithm, message: Bytes): Result<Bytes, CryptoError> {
        cryptoData(lyraCryptoSign(keyHandle, signatureId(algorithm), message), "signature")
    }

    /// Compute an X25519 shared value. Use a KDF before treating it as an encryption key.
    pub fn agree(peer: PublicKey): Result<Bytes, CryptoError> {
        cryptoData(lyraCryptoX25519(keyHandle, peer.keyHandle), "X25519")
    }
}
