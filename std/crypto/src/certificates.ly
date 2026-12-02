extern fn lyraCryptoCertificateDecode(input: Bytes): ManagedHandle;
extern fn lyraCryptoCertificateEncode(certificate: ManagedHandle): ManagedHandle;
extern fn lyraCryptoCertificateKey(certificate: ManagedHandle): ManagedHandle;
extern fn lyraCryptoTrustStore(): ManagedHandle;
extern fn lyraCryptoTrustStoreAdd(store: ManagedHandle, certificate: ManagedHandle): Int;
extern fn lyraCryptoCertificateChain(): ManagedHandle;
extern fn lyraCryptoCertificateChainAdd(chain: ManagedHandle, certificate: ManagedHandle): Int;
extern fn lyraCryptoCertificateVerify(store: ManagedHandle, chain: ManagedHandle, certificate: ManagedHandle,
    identityKind: Int, identity: String, hasTime: Bool, epoch: Int): Int;

/// A parsed X.509 certificate. Parsing does not establish trust.
pub class Certificate(val certificateHandle: ManagedHandle) {
    /// Decode exactly one DER certificate.
    pub static fn fromDer(input: Bytes): Result<Certificate, CryptoError> {
        val handle = lyraCryptoCertificateDecode(input)
        if handle.isNull() { Err(CryptoError(CryptoErrorKind.Invalid, "X.509 DER")) }
        else { Ok(Certificate(handle)) }
    }

    /// Decode one `CERTIFICATE` PEM block.
    pub static fn fromPem(input: String): Result<Certificate, CryptoError> {
        val operation = "PEM CERTIFICATE"
        val block = readPemBlock(input, operation)?
        if block.label == "CERTIFICATE" { Certificate.fromDer(block.bytes) }
        else { Err(CryptoError(CryptoErrorKind.Invalid, operation)) }
    }

    /// Encode this certificate as a single DER value.
    pub fn toDer(): Result<Bytes, CryptoError> { cryptoData(lyraCryptoCertificateEncode(certificateHandle), "X.509 DER") }
    /// Encode this certificate as a `CERTIFICATE` PEM block.
    pub fn toPem(): Result<String, CryptoError> { writePemKey(toDer()?, "CERTIFICATE") }
    /// Obtain the certificate's key when its algorithm is supported by `PublicKey`.
    pub fn publicKey(): Result<PublicKey, CryptoError> { checkedPublicKey(lyraCryptoCertificateKey(certificateHandle), "X.509 public key") }
}

/// A DNS name or numeric IP address to verify against TLS server certificate SANs.
pub enum CertificateIdentity {
    /// Match a DNS name against the certificate's DNS subject alternative names.
    Dns(String),
    /// Match an IPv4 or IPv6 address against IP subject alternative names.
    Ip(String),
}

/// Candidate issuer certificates to use when constructing a trust path.
pub class CertificateChain(val chainHandle: ManagedHandle) {
    /// Create an empty collection of candidate issuer certificates.
    pub static fn empty(): Result<CertificateChain, CryptoError> {
        val handle = lyraCryptoCertificateChain()
        if handle.isNull() { Err(CryptoError(CryptoErrorKind.Backend, "X.509 chain")) }
        else { Ok(CertificateChain(handle)) }
    }

    /// Add a candidate issuer for verification.
    pub fn add(certificate: Certificate): Result<Unit, CryptoError> {
        cryptoStatus(lyraCryptoCertificateChainAdd(chainHandle, certificate.certificateHandle), "X.509 chain")
    }
}

/// An explicit set of X.509 trust anchors chosen by the application.
pub class TrustStore(val storeHandle: ManagedHandle) {
    /// Opaque trust-store handle for SDK TLS bindings.
    pub fn nativeHandle(): ManagedHandle { storeHandle }

    /// Create a store with zero trust anchors.
    pub static fn empty(): Result<TrustStore, CryptoError> {
        val handle = lyraCryptoTrustStore()
        if handle.isNull() { Err(CryptoError(CryptoErrorKind.Backend, "X.509 trust store")) }
        else { Ok(TrustStore(handle)) }
    }

    /// Trust this certificate as a root in the store.
    pub fn addRoot(certificate: Certificate): Result<Unit, CryptoError> {
        cryptoStatus(lyraCryptoTrustStoreAdd(storeHandle, certificate.certificateHandle), "X.509 trust store")
    }

    /// Verify the leaf to an explicitly trusted anchor. Optional identity selects TLS server verification.
    /// Verification uses the system time unless an epoch second is supplied.
    pub fn verify(leaf: Certificate, intermediates: CertificateChain, identity: CertificateIdentity? = None,
        unixSeconds: Int? = None): Result<Bool, CryptoError> {
        val kind = match identity { Some(Dns(_)) => 1, Some(Ip(_)) => 2, None => 0 }
        val name = match identity { Some(Dns(value)) => value, Some(Ip(value)) => value, None => "" }
        val status = lyraCryptoCertificateVerify(storeHandle, intermediates.chainHandle, leaf.certificateHandle,
            kind, name, unixSeconds != None, unixSeconds ?? 0)
        if status == 0 { Ok(true) }
        else if status == 4 { Ok(false) }
        else { Err(cryptoError(status, "X.509 verification")) }
    }
}
