import std.io.{ByteView, MutableByteView, ReadResult, TransferFailure}
import std.task.{ResourceScope}

extern fn lyraNetOpenOptions(dualStack: Bool, reuseAddress: Bool): ManagedHandle;
extern fn lyraNetDialList(count: Int): ManagedHandle;
extern fn lyraNetDialListSet(list: ManagedHandle, index: Int, host: String, port: Int, scope: Int): Bool;
extern fn lyraNetDialOptions(candidates: ManagedHandle, fallbackDelay: Int): ManagedHandle;
extern fn lyraNetOpenAsync(kind: Int, host: String, port: Int, scope: Int, backlog: Int, scoped: Bool, options: ManagedHandle): Task<ManagedHandle>;
extern fn lyraNetControlAsync(kind: Int, socket: ManagedHandle, scoped: Bool): Task<ManagedHandle>;
extern fn lyraNetAcceptScoped(socket: ManagedHandle, owner: ManagedHandle): Task<ManagedHandle>;
extern fn lyraNetTransferAsync(kind: Int, socket: ManagedHandle, bytes: ManagedHandle): Task<ManagedHandle>;
extern fn lyraNetSendAsync(socket: ManagedHandle, bytes: ManagedHandle, host: String, port: Int, scope: Int): Task<ManagedHandle>;
extern fn lyraNetOptionAsync(socket: ManagedHandle, option: Int, value: Int, group: String, source: String): Task<ManagedHandle>;
extern fn lyraNetStatus(result: ManagedHandle): Int;
extern fn lyraNetCount(result: ManagedHandle): Int;
extern fn lyraNetEof(status: Int): Bool;
extern fn lyraNetTruncated(result: ManagedHandle): Bool;
extern fn lyraNetUncertain(result: ManagedHandle): Bool;
extern fn lyraNetEndpoint(result: ManagedHandle): ManagedHandle;
extern fn lyraNetAddressHost(result: ManagedHandle): String;
extern fn lyraNetAddressPort(result: ManagedHandle): Int;
extern fn lyraNetAddressScope(result: ManagedHandle): Int;
extern fn lyraNetEndpointHost(socket: ManagedHandle, peer: Bool): String;
extern fn lyraNetEndpointPort(socket: ManagedHandle, peer: Bool): Int;
extern fn lyraNetEndpointScope(socket: ManagedHandle, peer: Bool): Int;

const dialOp: Int = 0
const listenOp: Int = 1
const bindUdpOp: Int = 2
const acceptOp: Int = 3
const readOp: Int = 4
const writeOp: Int = 5
const shutdownOp: Int = 6
const closeOp: Int = 7
const receiveOp: Int = 8

fn multicastInterface(local: IpAddress?, scopeId: Int, version6: Bool, operation: String): Result<String, NetError> {
    if let Some(address) = local {
        if address.isV6() != version6 { return Err(invalidAddress(operation, "group and interface address families differ")) }
    }
    if scopeId < 0 || scopeId > 4294967295 || (!version6 && scopeId != 0) {
        return Err(invalidAddress(operation, "invalid IPv6 interface scope"))
    }
    val source = if let Some(address) = local { address.toString() } else if scopeId != 0 { "::" } else { "" }
    Ok(if scopeId == 0 { source } else { "${source}%${scopeId}" })
}

/// Common full-duplex byte transport used by protocol implementations.
pub trait Transport {
    /// Read a prefix into caller memory, possibly returning EOF with data.
    async fn readInto(destination: MutableByteView): ReadResult
    /// Send a prefix, reporting known progress if sending fails.
    async fn writeSome(source: ByteView): Result<Int, TransferFailure>
    /// End the send half while keeping the receive half available.
    async fn shutdownWrite(): Result<Unit, NetError>
    /// Close the transport and wake blocked operations. Repeated close is safe.
    async fn close(): Unit
    /// Protocol selected by a negotiation such as TLS ALPN, if available.
    fn negotiatedProtocol(): Bytes?
    /// Numeric IP address of the connected peer, when the transport has one.
    fn remoteAddress(): SocketAddress? { None }
}

/// An acceptor for transports. Concurrent accept calls wait independently.
pub trait Listener {
    /// Accept a connection and register its cleanup in `scope` before delivery.
    /// Return `Handshake` when a rejected peer leaves the listener available for further accepts.
    async fn acceptTransport(scope: ResourceScope): Result<dyn Transport, NetError>
    /// Stop future accepts and wake tasks waiting on this listener.
    async fn close(): Unit
}

fn socketAddress(socket: ManagedHandle, peer: Bool): SocketAddress {
    SocketAddress(IpAddress(lyraNetEndpointHost(socket, peer)), lyraNetEndpointPort(socket, peer), lyraNetEndpointScope(socket, peer))
}

fn socketResult(operation: String, result: ManagedHandle): Result<ManagedHandle, NetError> {
    val status = lyraNetStatus(result)
    if status == 0 { Ok(lyraNetEndpoint(result)) } else { Err(netError(operation, status)) }
}

fn openSocket(kind: Int, address: SocketAddress, backlog: Int = 0, scoped: Bool = false, dualStack: Bool = false,
    reuseAddress: Bool = false): Task<ManagedHandle> {
    lyraNetOpenAsync(kind, address.ip.toString(), address.port, address.scopeId, backlog, scoped, lyraNetOpenOptions(dualStack, reuseAddress))
}

async fn closeSocket(socket: ManagedHandle): Unit {
    val _ = await lyraNetControlAsync(closeOp, socket, false)
}

async fn readSocket(socket: ManagedHandle, operation: String, destination: MutableByteView): ReadResult {
    val result = await lyraNetTransferAsync(readOp, socket, destination.nativeHandle())
    val status = lyraNetStatus(result)
    val count = lyraNetCount(result)
    if status == 0 { ReadResult.Data(count) }
    else if lyraNetEof(status) { ReadResult.End(count) }
    else { ReadResult.Failed(count, Error(netError(operation, status))) }
}

async fn writeSocket(socket: ManagedHandle, operation: String, source: ByteView): Result<Int, TransferFailure> {
    val result = await lyraNetTransferAsync(writeOp, socket, source.nativeHandle())
    val status = lyraNetStatus(result)
    val count = lyraNetCount(result)
    if status == 0 { Ok(count) }
    else { Err(TransferFailure(count, Error(netError(operation, status)), uncertain: lyraNetUncertain(result))) }
}

async fn shutdownSocket(socket: ManagedHandle, operation: String): Result<Unit, NetError> {
    val status = lyraNetStatus(await lyraNetControlAsync(shutdownOp, socket, false))
    if status == 0 { Ok({}) } else { Err(netError(operation, status)) }
}

async fn socketOption(socket: ManagedHandle, name: String, option: Int, value: Int = 0,
    group: String = "", source: String = ""): Result<Unit, NetError> {
    val status = lyraNetStatus(await lyraNetOptionAsync(socket, option, value, group, source))
    if status == 0 { Ok({}) } else { Err(netError(name, status)) }
}

/// A TCP connection. One read and one write may be in flight simultaneously.
pub class TcpConnection {
    val socket: ManagedHandle
    /// Name of the original dial target, when resolved by name.
    pub val serverName: String?
    init(socket: ManagedHandle, serverName: String? = None) { this.socket = socket; this.serverName = serverName }

    /// Address assigned to the local socket.
    pub fn localAddress(): SocketAddress { socketAddress(socket, false) }
    /// Numeric address at the remote end of the socket.
    pub fn peerAddress(): SocketAddress { socketAddress(socket, true) }
    /// Expose the TCP peer through the common transport interface.
    pub fn remoteAddress(): SocketAddress? { Some(peerAddress()) }
    /// A plain TCP socket has no negotiated application protocol.
    pub fn negotiatedProtocol(): Bytes? { None }

    /// Toggle TCP_NODELAY for small writes.
    pub async fn setNoDelay(enabled: Bool): Result<Unit, NetError> {
        await socketOption(socket, "TCP no-delay", 0, if enabled { 1 } else { 0 })
    }

    /// Schedule keepalive probes after `idleSeconds`; zero disables keepalive.
    pub async fn setKeepAlive(idleSeconds: Int): Result<Unit, NetError> {
        if idleSeconds < 0 || idleSeconds > 2147483647 {
            return Err(invalidAddress("TCP keepalive", "expected an idle time in 0..2147483647 seconds"))
        }
        await socketOption(socket, "TCP keepalive", 1, idleSeconds)
    }

    /// Wait for TCP bytes or a peer FIN. One read may be in flight.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        await readSocket(socket, "TCP read", destination)
    }

    /// Send a prefix of `source`. One write may be in flight.
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        await writeSocket(socket, "TCP write", source)
    }

    /// Send FIN after accepted writes. The read half remains available.
    pub async fn shutdownWrite(): Result<Unit, NetError> {
        await shutdownSocket(socket, "TCP shutdown")
    }

    /// Close both halves and wait for native socket cleanup.
    pub async fn close(): Unit { await closeSocket(socket) }
}

/// A TCP listener with independently cancellable accept operations.
pub class TcpListener {
    val socket: ManagedHandle
    init(socket: ManagedHandle) { this.socket = socket }

    /// Bound address, including the actual port assigned by the operating system.
    pub fn localAddress(): SocketAddress { socketAddress(socket, false) }

    /// Accept a TCP connection owned by the caller.
    pub async fn accept(): Result<TcpConnection, NetError> {
        val result = await lyraNetControlAsync(acceptOp, socket, false)
        Ok(TcpConnection(socketResult("TCP accept", result)?))
    }

    /// Accept through the common transport interface and transfer cleanup to `scope`.
    pub async fn acceptTransport(scope: ResourceScope): Result<dyn Transport, NetError> {
        val result = await lyraNetAcceptScoped(socket, scope.nativeHandle())
        val connection = TcpConnection(socketResult("TCP accept", result)?)
        Ok(connection as dyn Transport)
    }

    /// Run a callback with an accepted connection and close it when the callback's scope ends.
    pub async fn withAccepted<T>(body: (TcpConnection) -> Task<T>): Result<T, NetError> {
        val result = await lyraNetControlAsync(acceptOp, socket, true)
        val connection = TcpConnection(socketResult("TCP accept", result)?)
        Ok(await body(connection))
    }

    /// Stop accepting connections and wait for native listener cleanup.
    pub async fn close(): Unit { await closeSocket(socket) }
}

/// Listen on an IPv4 or IPv6 address. Use `dualStack` on an IPv6 wildcard endpoint for IPv4 too.
pub async fn listenTcp(address: SocketAddress, backlog: Int = 128, dualStack: Bool = false): Result<TcpListener, NetError> {
    if dualStack && address.ip.toString() != "::" {
        return Err(invalidAddress("TCP listen", "dual-stack mode requires the IPv6 wildcard address"))
    }
    val opened = await openSocket(listenOp, address, backlog, dualStack: dualStack)
    Ok(TcpListener(socketResult("TCP listen", opened)?))
}

/// Bind a listener for the duration of a callback and its child tasks.
pub async fn withTcpListener<T>(address: SocketAddress, body: (TcpListener) -> Task<T>, backlog: Int = 128,
    dualStack: Bool = false): Result<T, NetError> {
    if dualStack && address.ip.toString() != "::" {
        return Err(invalidAddress("TCP listen", "dual-stack mode requires the IPv6 wildcard address"))
    }
    val opened = await openSocket(listenOp, address, backlog, scoped: true, dualStack: dualStack)
    val listener = TcpListener(socketResult("TCP listen", opened)?)
    Ok(await body(listener))
}

/// Timing for overlapping TCP attempts when a resolver returns multiple addresses.
pub struct TcpDialOptions(
    /// Milliseconds between attempts while earlier addresses are still pending, in `10..2000`.
    pub val fallbackDelayMs: Int = 250,
)

fn dialCandidates(addresses: List<SocketAddress>, delay: Int): Result<ManagedHandle, NetError> {
    val preferred: List<SocketAddress> = []
    val alternate: List<SocketAddress> = []
    val version6 = addresses[0].ip.isV6()
    for address in addresses {
        if address.ip.isV6() == version6 { preferred.add(address) } else { alternate.add(address) }
    }
    val list = lyraNetDialList(addresses.size)
    var index = 0
    val rounds = if preferred.size > alternate.size { preferred.size } else { alternate.size }
    for slot in 0..<rounds {
        for family in [preferred, alternate] {
            if slot < family.size {
                val address = family[slot]
                if !lyraNetDialListSet(list, index, address.ip.toString(), address.port, address.scopeId) {
                    return Err(invalidAddress("TCP dial", "resolver returned an invalid socket address"))
                }
                index += 1
            }
        }
    }
    Ok(lyraNetDialOptions(list, delay))
}

async fn connect<T>(target: Endpoint, resolver: dyn Resolver, body: (TcpConnection) -> Task<T>, scoped: Bool,
    options: TcpDialOptions): Result<T, NetError> {
    if options.fallbackDelayMs < 10 || options.fallbackDelayMs > 2000 {
        return Err(invalidAddress("TCP dial", "fallback delay must be in 10..2000 milliseconds"))
    }
    val name: String? = match target { Host(host, _) => Some(host), Address(_) => None }
    val candidates: List<SocketAddress> = match target {
        Host(host, port) => await resolver.resolve(host, port)?,
        Address(address) => [address],
    }
    if candidates.size == 0 { return Err(NetError("TCP dial", "resolver returned no addresses")) }
    val opened = if candidates.size == 1 { await openSocket(dialOp, candidates[0], scoped: scoped) }
        else { await lyraNetOpenAsync(dialOp, "", 0, 0, 0, scoped, dialCandidates(candidates, options.fallbackDelayMs)?) }
    val socket = socketResult("TCP dial", opened)?
    Ok(await body(TcpConnection(socket, name)))
}

/// Create a cold dial task. Address families alternate, with pending attempts allowed to overlap.
/// The caller owns the first successful socket after all other attempts have closed.
pub fn dialTcp(target: Endpoint, resolver: dyn Resolver = SystemResolver() as dyn Resolver,
    options: TcpDialOptions = TcpDialOptions()): Task<Result<TcpConnection, NetError>> {
    connect<TcpConnection>(target, resolver, async (connection: TcpConnection): TcpConnection => { connection }, false, options)
}

/// Connect for the duration of a callback and its child tasks.
pub fn withTcp<T>(target: Endpoint, body: (TcpConnection) -> Task<T>, resolver: dyn Resolver = SystemResolver() as dyn Resolver,
    options: TcpDialOptions = TcpDialOptions()): Task<Result<T, NetError>> {
    connect<T>(target, resolver, body, true, options)
}

/// Metadata for one UDP datagram delivered into a caller-provided range.
pub struct Datagram(
    /// Address and port from which the packet arrived.
    pub val source: SocketAddress,
    /// Number of datagram bytes copied into the range.
    pub val count: Int,
    /// The datagram exceeded the range and its remaining bytes were discarded.
    pub val truncated: Bool,
)

/// A UDP socket whose operations preserve datagram boundaries.
pub class UdpSocket {
    val socket: ManagedHandle
    init(socket: ManagedHandle) { this.socket = socket }

    /// Bound socket address and actual port.
    pub fn localAddress(): SocketAddress { socketAddress(socket, false) }

    /// Permit or forbid sending IPv4 broadcast packets.
    pub async fn setBroadcast(enabled: Bool): Result<Unit, NetError> {
        await socketOption(socket, "UDP broadcast", 2, if enabled { 1 } else { 0 })
    }

    /// Enable or disable local delivery of outgoing multicast packets.
    pub async fn setMulticastLoop(enabled: Bool): Result<Unit, NetError> {
        await socketOption(socket, "UDP multicast loop", 3, if enabled { 1 } else { 0 })
    }

    /// Set the multicast time-to-live or IPv6 hop limit.
    pub async fn setMulticastTtl(hops: Int): Result<Unit, NetError> {
        if hops < 0 || hops > 255 { return Err(invalidAddress("UDP multicast TTL", "expected a value in 0..255")) }
        await socketOption(socket, "UDP multicast TTL", 4, hops)
    }

    /// Choose an interface for outgoing multicast packets. Omit both arguments to reset the default.
    pub async fn setMulticastInterface(local: IpAddress? = None, scopeId: Int = 0): Result<Unit, NetError> {
        val version6 = if let Some(address) = local { address.isV6() } else { localAddress().ip.isV6() }
        val interface = multicastInterface(local, scopeId, version6, "UDP multicast interface")?
        await socketOption(socket, "UDP multicast interface", 7, source: interface)
    }

    /// Join a multicast group on the default interface or on `local` with an optional IPv6 scope.
    pub async fn joinMulticast(group: IpAddress, local: IpAddress? = None, scopeId: Int = 0): Result<Unit, NetError> {
        await membership(5, "UDP join group", group, local, scopeId)
    }

    /// Leave a group on the same interface used when joining it.
    pub async fn leaveMulticast(group: IpAddress, local: IpAddress? = None, scopeId: Int = 0): Result<Unit, NetError> {
        await membership(6, "UDP leave group", group, local, scopeId)
    }

    async fn membership(option: Int, name: String, group: IpAddress, local: IpAddress?, scopeId: Int): Result<Unit, NetError> {
        if !group.isMulticast() { return Err(invalidAddress(name, "expected a multicast group address")) }
        val interface = multicastInterface(local, scopeId, group.isV6(), name)?
        await socketOption(socket, name, option, group: group.toString(), source: interface)
    }

    /// Receive exactly one packet, including a packet with an empty payload.
    pub async fn receive(destination: MutableByteView): Result<Datagram, NetError> {
        val result = await lyraNetTransferAsync(receiveOp, socket, destination.nativeHandle())
        val status = lyraNetStatus(result)
        if status != 0 { return Err(netError("UDP receive", status)) }
        val source = SocketAddress(IpAddress(lyraNetAddressHost(result)), lyraNetAddressPort(result), lyraNetAddressScope(result))
        Ok(Datagram(source, lyraNetCount(result), lyraNetTruncated(result)))
    }

    /// Send one datagram with the contents of `source`.
    pub async fn send(source: ByteView, destination: SocketAddress): Result<Unit, NetError> {
        val result = await lyraNetSendAsync(socket, source.nativeHandle(), destination.ip.toString(), destination.port, destination.scopeId)
        val status = lyraNetStatus(result)
        if status == 0 { Ok({}) } else { Err(netError("UDP send", status)) }
    }

    /// Close the socket and wake any pending receive.
    pub async fn close(): Unit { await closeSocket(socket) }
}

/// Bind a caller-owned UDP socket. Address reuse follows host multicast binding rules.
pub async fn bindUdp(address: SocketAddress, dualStack: Bool = false, reuseAddress: Bool = false): Result<UdpSocket, NetError> {
    val opened = await openSocket(bindUdpOp, address, dualStack: dualStack, reuseAddress: reuseAddress)
    Ok(UdpSocket(socketResult("UDP bind", opened)?))
}

/// Bind a UDP socket for the duration of a callback and its child tasks.
pub async fn withUdpSocket<T>(address: SocketAddress, body: (UdpSocket) -> Task<T>, dualStack: Bool = false,
    reuseAddress: Bool = false): Result<T, NetError> {
    val opened = await openSocket(bindUdpOp, address, scoped: true, dualStack: dualStack, reuseAddress: reuseAddress)
    val socket = UdpSocket(socketResult("UDP bind", opened)?)
    Ok(await body(socket))
}
