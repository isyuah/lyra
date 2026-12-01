import std.crypto.{Certificate, TrustStore}
import std.io.{ByteBuffer, ByteView, MutableByteView, ReadResult, TransferFailure, writeAllAsync}
import std.net.{IpAddress, Listener, NetError, NetErrorKind, SocketAddress, Transport, domainToAscii}
import std.sync.{Mutex, withLock}
import std.task.{ResourceScope, withResources, withTimeout}
import std.text.{StringOps}

extern fn lyraTlsEngine(server: Bool, name: String, firstPem: Bytes, secondPem: Bytes, alpn: Bytes, customTrust: Bool): ManagedHandle;
extern fn lyraTlsTrustStore(engine: ManagedHandle, store: ManagedHandle): Bool;
extern fn lyraTlsClientIdentity(engine: ManagedHandle, chain: Bytes, key: Bytes): Bool;
extern fn lyraTlsClientAuthentication(engine: ManagedHandle, store: ManagedHandle, required: Bool): Bool;
extern fn lyraTlsNamedIdentity(engine: ManagedHandle, name: String, chain: Bytes, key: Bytes): Bool;
extern fn lyraTlsPeerDer(engine: ManagedHandle): Bytes;
extern fn lyraTlsHandshake(engine: ManagedHandle): Int;
extern fn lyraTlsShutdown(engine: ManagedHandle): Int;
extern fn lyraTlsEndInput(engine: ManagedHandle): Unit;
extern fn lyraTlsFeed(engine: ManagedHandle, source: ManagedHandle): Int;
extern fn lyraTlsFlush(engine: ManagedHandle, destination: ManagedHandle): Int;
extern fn lyraTlsRead(engine: ManagedHandle, destination: ManagedHandle): Int;
extern fn lyraTlsWrite(engine: ManagedHandle, source: ManagedHandle): Int;
extern fn lyraTlsAlpn(engine: ManagedHandle): Bytes;
extern fn lyraTlsRelease(engine: ManagedHandle): Unit;

const wantInput: Int = -1
const wantOutput: Int = -2
const end: Int = -3
const truncated: Int = -5

/// Certificate identity, trust roots and ALPN configuration for a TLS client.
pub struct ClientConfig(
    /// Certificate identity checked independently of the underlying transport.
    pub val serverName: String,
    /// Empty selects the platform trust store.
    pub val trustPem: Bytes = b"",
    /// ALPN identifiers offered during negotiation, in preference order.
    pub val protocols: FrozenList<Bytes> = FrozenList<Bytes>([]),
    /// Client certificate chain and private key offered when requested by the server.
    pub val identity: TlsIdentity? = None,
    /// Explicit trust anchors shared with other TLS connections and X.509 verification.
    pub val trustStore: TrustStore? = None,
)

/// Server certificate chain, private key and ALPN configuration.
pub struct ServerConfig(
    /// PEM certificate chain in leaf-first order.
    pub val certificateChain: Bytes,
    /// PEM private key matching the leaf certificate.
    pub val privateKey: Bytes,
    /// Supported ALPN identifiers in server preference order.
    pub val protocols: FrozenList<Bytes> = FrozenList<Bytes>([]),
    /// Validate client certificates during the handshake when configured.
    pub val clientAuthentication: ClientAuthentication? = None,
    /// Choose a certificate by exact SNI name or a single leftmost wildcard label.
    pub val namedIdentities: FrozenList<NamedIdentity> = FrozenList<NamedIdentity>([]),
)

/// A leaf-first PEM certificate chain and matching private key.
pub struct TlsIdentity(
    /// PEM certificate chain beginning with the end-entity certificate.
    pub val certificateChain: Bytes,
    /// PEM private key corresponding to the end-entity certificate.
    pub val privateKey: Bytes,
)

/// Certificate settings associated with one server name for SNI.
pub struct NamedIdentity(
    /// Exact DNS name or a pattern with `*` for the single leftmost label.
    pub val name: String,
    /// Certificate chain and key selected when the handshake's SNI name matches.
    pub val identity: TlsIdentity,
)

/// TLS server policy for accepting certificates from clients.
pub struct ClientAuthentication(
    /// Reusable trust anchors against which the client certificate is verified.
    pub val trust: TrustStore,
    /// Reject clients that do not present a certificate when `true`.
    pub val required: Bool = true,
)

fn problem(operation: String, detail: String, kind: NetErrorKind = NetErrorKind.Transport): NetError {
    NetError("TLS " + operation, detail, kind: kind)
}

fn earlyEnd(): NetError { problem("read", "transport ended before close_notify", NetErrorKind.Truncated) }

fn tlsName(name: String): Result<String, NetError> {
    if let Ok(ip) = IpAddress.parse(name) { return Ok(ip.toString()) }
    val ascii = domainToAscii(name)?
    Ok(if ascii.endsWith(".") { ascii.substring(0, ascii.size - 1) } else { ascii })
}

fn alpnWire(protocols: FrozenList<Bytes>): Result<Bytes, NetError> {
    var total = 0
    for protocol in protocols {
        if protocol.size < 1 || protocol.size > 255 || total > 65534 - protocol.size {
            return Err(problem("configure", "invalid ALPN identifier or list size", NetErrorKind.Invalid))
        }
        total += 1 + protocol.size
    }
    val wire = ByteBuffer(total)
    val bytes = wire.writable()
    var offset = 0
    for protocol in protocols {
        bytes.set(offset, protocol.size.toUInt8Checked().unwrap()).unwrap()
        bytes.slice(offset + 1, offset + 1 + protocol.size).copyFrom(ByteView.of(protocol)).unwrap()
        offset += 1 + protocol.size
    }
    Ok(wire.view().snapshot().unwrap())
}

class Flight {
    val connection: TlsConnection
    val reading: Bool
    var started: Bool = false
    var settled: Bool = false
    var fatal: Bool = false
    init(connection: TlsConnection, reading: Bool) { this.connection = connection; this.reading = reading }

    async fn finish(): Unit {
        if !started { return }
        withLock(connection.mutex) {
            connection.active -= 1
            if reading { connection.reading = false } else { connection.writing = false }
            if !settled || fatal { connection.closed = true }
            if connection.closed && connection.active == 0 { lyraTlsRelease(connection.engine) }
            {}
        }
        if !settled || fatal { await connection.base.close() }
    }
}

class FlushPermit {
    val connection: TlsConnection
    var held: Bool = false
    init(connection: TlsConnection) { this.connection = connection }
    fn release(): Unit {
        if !held { return }
        withLock(connection.mutex) {
            connection.flushing = false
            val previous = connection.outputChanged
            connection.outputChanged = Channel<Unit>(0)
            previous.close()
        }
    }
}

/// TLS over an arbitrary full-duplex byte transport, including a proxy tunnel.
pub class TlsConnection {
    val base: dyn Transport
    val engine: ManagedHandle
    val mutex: Mutex = Mutex()
    val incoming: ByteBuffer = ByteBuffer(16384)
    val outgoing: ByteBuffer = ByteBuffer(16384)
    var reading: Bool = false
    var writing: Bool = false
    var closed: Bool = false
    var writeEnded: Bool = false
    var inputEnded: Bool = false
    var inputFailure: NetError? = None
    var flushing: Bool = false
    var outputChanged: Channel<Unit> = Channel<Unit>(0)
    var active: Int = 0
    var selected: Bytes = b""

    init(base: dyn Transport, engine: ManagedHandle) { this.base = base; this.engine = engine }

    /// Return the negotiated ALPN identifier if one was selected.
    pub fn negotiatedProtocol(): Bytes? { if selected.size == 0 { None } else { Some(selected) } }
    /// Retain the underlying transport's numeric peer address through TLS.
    pub fn remoteAddress(): SocketAddress? { base.remoteAddress() }

    /// The negotiated peer's leaf certificate, available while this connection is open.
    pub fn peerCertificate(): Certificate? {
        withLock(mutex) {
            if closed { return None }
            val der = lyraTlsPeerDer(engine)
            if der.size == 0 { None } else { Some(Certificate.fromDer(der).unwrap()) }
        }
    }

    fn start(flight: Flight, operation: String): Result<Unit, NetError> {
        withLock(mutex) {
            if closed || (!flight.reading && writeEnded) { return Err(problem(operation, "stream is closed", NetErrorKind.Closed)) }
            if (if flight.reading { reading } else { writing }) { return Err(problem(operation, "direction is busy", NetErrorKind.Busy)) }
            if flight.reading { reading = true } else { writing = true }
            active += 1
            flight.started = true
            Ok({})
        }
    }

    async fn receive(): Result<Unit, NetError> {
        val previous = withLock(mutex) {
            if inputEnded { Some(inputFailure ?? earlyEnd()) } else { None }
        }
        if let Some(error) = previous { return Err(error) }
        val received = await base.readInto(incoming.writable())
        val count = match received { Data(size) => size, End(size) => size, Failed(size, _) => size }
        withLock(mutex) {
            val fed = lyraTlsFeed(engine, incoming.view(0, count).nativeHandle())
            if fed != count { return Err(problem("read", "TLS input capacity exhausted")) }
            match received {
                Data(_) => {},
                End(_) => { inputEnded = true; lyraTlsEndInput(engine) },
                Failed(_, error) => { inputFailure = Some(problem("read", error.message)); inputEnded = true; lyraTlsEndInput(engine) },
            }
            Ok({})
        }
    }

    async fn send(): Result<Unit, NetError> {
        val permit = FlushPermit(this)
        defer permit.release()
        while true {
            val wait = withLock(mutex) {
                if flushing { Some(outputChanged) }
                else { flushing = true; permit.held = true; None }
            }
            if let Some(signal) = wait { val _ = await signal.receive() }
            else { break }
        }
        while true {
            val count = withLock(mutex) { lyraTlsFlush(engine, outgoing.writable().nativeHandle()) }
            if count == 0 { return Ok({}) }
            if let Err(error) = await writeAllAsync(base, outgoing.view(0, count)) {
                return Err(problem("write", error.message()))
            }
        }
        Ok({})
    }

    async fn handshake(): Result<Unit, NetError> {
        while true {
            val status = withLock(mutex) { lyraTlsHandshake(engine) }
            await send()?
            if status == 0 { selected = withLock(mutex) { lyraTlsAlpn(engine) }; return Ok({}) }
            if status == wantInput { await receive()? }
            else if status != wantOutput { return Err(problem("handshake", "peer or certificate verification failed")) }
        }
        Ok({})
    }

    /// Read plaintext. A peer `close_notify` yields EOF and an abrupt transport end reports failure.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        await withResources<ReadResult>(async (scope: ResourceScope): ReadResult => {
            val flight = scope.adopt(Flight(this, true), (value: Flight) => { value.finish() })
            if let Err(error) = start(flight, "read") { return ReadResult.Failed(0, Error(error)) }
            if destination.size == 0 { flight.settled = true; return ReadResult.Data(0) }
            match await destination.withWriteLease<ReadResult>((view: MutableByteView) => { readRecord(view, flight) }) {
                Ok(result) => result,
                Err(error) => { flight.settled = true; ReadResult.Failed(0, Error(error)) },
            }
        })
    }

    async fn readRecord(destination: MutableByteView, flight: Flight): ReadResult {
        while true {
            val status = withLock(mutex) { lyraTlsRead(engine, destination.nativeHandle()) }
            if let Err(error) = await send() {
                flight.fatal = true
                return ReadResult.Failed(if status > 0 { status } else { 0 }, Error(error))
            }
            if status > 0 { flight.settled = true; return ReadResult.Data(status) }
            if status == end { flight.settled = true; return ReadResult.End(0) }
            if status == wantInput {
                if let Err(error) = await receive() { flight.fatal = true; return ReadResult.Failed(0, Error(error)) }
            } else if status != wantOutput {
                flight.fatal = true
                val error = if status == truncated { withLock(mutex) { inputFailure ?? earlyEnd() } }
                    else { problem("read", "TLS record read failed") }
                return ReadResult.Failed(0, Error(error))
            }
        }
        ReadResult.End(0)
    }

    /// Encrypt and forward a prefix of `source`. One plaintext write may be in flight.
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        await withResources<Result<Int, TransferFailure>>(async (scope: ResourceScope): Result<Int, TransferFailure> => {
            val flight = scope.adopt(Flight(this, false), (value: Flight) => { value.finish() })
            if let Err(error) = start(flight, "write") { return Err(TransferFailure(0, Error(error))) }
            val count = if source.size < 16384 { source.size } else { 16384 }
            if count == 0 { flight.settled = true; return Ok(0) }
            match await source.slice(0, count).withReadLease<Result<Int, TransferFailure>>((view: ByteView) => { writeRecord(view, flight) }) {
                Ok(result) => result,
                Err(error) => { flight.settled = true; return Err(TransferFailure(0, Error(error))) },
            }
        })
    }

    async fn writeRecord(source: ByteView, flight: Flight): Result<Int, TransferFailure> {
        var status = withLock(mutex) { lyraTlsWrite(engine, source.nativeHandle()) }
        while status == wantOutput {
            if let Err(error) = await send() { return Err(TransferFailure(0, Error(error), uncertain: true)) }
            status = withLock(mutex) { lyraTlsWrite(engine, source.nativeHandle()) }
        }
        if status < 0 {
            flight.fatal = true
            return Err(TransferFailure(0, Error(problem("write", "TLS record write failed")), uncertain: true))
        }
        if let Err(error) = await send() { return Err(TransferFailure(0, Error(error), uncertain: true)) }
        flight.settled = true
        Ok(status)
    }

    /// Send `close_notify`, then close the send half of the transport.
    pub async fn shutdownWrite(): Result<Unit, NetError> {
        val ended = withLock(mutex) { writeEnded }
        if ended { return Ok({}) }
        await withResources<Result<Unit, NetError>>(async (scope: ResourceScope): Result<Unit, NetError> => {
            val flight = scope.adopt(Flight(this, false), (value: Flight) => { value.finish() })
            start(flight, "shutdown")?
            var status = wantOutput
            while status == wantOutput {
                status = withLock(mutex) { lyraTlsShutdown(engine) }
                await send()?
            }
            if status != 0 { return Err(problem("shutdown", "cannot send close_notify")) }
            await base.shutdownWrite()?
            withLock(mutex) { writeEnded = true }
            flight.settled = true
            Ok({})
        })
    }

    /// Close the TLS engine and underlying transport. Call `shutdownWrite` first for a protocol shutdown.
    pub async fn close(): Unit {
        await withResources<Unit>(async (scope: ResourceScope): Unit => {
            val _ = scope.adopt(base, (value: dyn Transport) => { value.close() })
            withLock(mutex) {
                closed = true
                if active == 0 { lyraTlsRelease(engine) }
                {}
            }
        })
    }
}

class Handshake {
    val stream: TlsConnection
    var transferred: Bool = false
    init(stream: TlsConnection) { this.stream = stream }
    async fn abandon(): Unit { if !transferred { await stream.close() } }
}

async fn open(owner: ResourceScope, base: dyn Transport, server: Bool, name: String, first: Bytes, second: Bytes,
    protocols: FrozenList<Bytes>, configure: (ManagedHandle) -> Bool, customTrust: Bool = false): Result<TlsConnection, NetError> {
    await withResources<Result<TlsConnection, NetError>>(async (scope: ResourceScope): Result<TlsConnection, NetError> => {
        val wire = alpnWire(protocols)?
        val opened = await blocking {
            val engine = lyraTlsEngine(server, name, first, second, wire, customTrust)
            if engine.isNull() { return None }
            if !configure(engine) { lyraTlsRelease(engine); return None }
            Some(scope.adopt(Handshake(TlsConnection(base, engine)), (value: Handshake) => { value.abandon() }))
        }
        val handoff = match opened {
            Some(value) => value,
            None => { return Err(problem("configure", "invalid certificate, identity, or protocol configuration", NetErrorKind.Invalid)) },
        }
        val stream = handoff.stream
        if let Err(error) = await stream.handshake() { return Err(NetError(error.operation, error.detail, error.code, NetErrorKind.Handshake)) }
        val _ = owner.adopt(stream, (value: TlsConnection) => { value.close() })
        handoff.transferred = true
        Ok(stream)
    })
}

/// Perform a verified client handshake and transfer TLS cleanup to `scope`.
pub async fn connect(scope: ResourceScope, transport: dyn Transport, config: ClientConfig): Result<TlsConnection, NetError> {
    if config.trustPem.size != 0 && config.trustStore != None {
        return Err(problem("configure", "choose either trustPem or trustStore", NetErrorKind.Invalid))
    }
    await open(scope, transport, false, tlsName(config.serverName)?, config.trustPem, b"", config.protocols, (engine: ManagedHandle): Bool => {
        if let Some(trust) = config.trustStore {
            if !lyraTlsTrustStore(engine, trust.nativeHandle()) { return false }
        }
        if let Some(identity) = config.identity { return lyraTlsClientIdentity(engine, identity.certificateChain, identity.privateKey) }
        true
    }, customTrust: config.trustStore != None)
}

/// Perform a server handshake over an accepted transport and transfer cleanup to `scope`.
pub async fn accept(scope: ResourceScope, transport: dyn Transport, config: ServerConfig): Result<TlsConnection, NetError> {
    await open(scope, transport, true, "", config.certificateChain, config.privateKey, config.protocols, (engine: ManagedHandle): Bool => {
        if let Some(authentication) = config.clientAuthentication {
            if !lyraTlsClientAuthentication(engine, authentication.trust.nativeHandle(), authentication.required) { return false }
        }
        for named in config.namedIdentities {
            val wildcard = named.name.startsWith("*.")
            val name = match tlsName(if wildcard { named.name.substring(2) } else { named.name }) {
                Ok(value) => value,
                Err(_) => { return false },
            }
            val pattern = if wildcard { "*." + name } else { name }
            if !lyraTlsNamedIdentity(engine, pattern, named.identity.certificateChain, named.identity.privateKey) { return false }
        }
        true
    })
}

/// Adapts an existing listener to accept TLS instead of plaintext.
pub class TlsListener(
    /// Listener supplying plaintext transports for the handshake.
    pub val base: dyn Listener,
    /// Configured server identity and application protocols.
    pub val config: ServerConfig,
    /// Maximum handshake duration per accepted connection, in milliseconds.
    pub val handshakeTimeoutMs: Int = 5000,
) {
    /// Accept a transport, complete its handshake and register both layers with `scope`.
    pub async fn acceptTransport(scope: ResourceScope): Result<dyn Transport, NetError> {
        val transport = await base.acceptTransport(scope)?
        match awaitOutcome(withTimeout(handshakeTimeoutMs, accept(scope, transport, config))) {
            Completed(Ok(secured)) => Ok(secured as dyn Transport),
            Completed(Err(error)) => Err(error),
            Cancelled(_) => Err(problem("handshake", "handshake deadline expired", NetErrorKind.Handshake)),
            Failed(error) => throw error,
        }
    }

    /// Close the underlying listener and wake accepts that are waiting for a connection.
    pub async fn close(): Unit { await base.close() }
}
