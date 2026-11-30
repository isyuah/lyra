import std.io.{ByteView, MutableByteView, ReadResult, TransferFailure}
import std.task.{ResourceScope}

extern fn lyraNetOpenAsync(kind: Int, host: String, port: Int, scope: Int, backlog: Int, scoped: Bool): Task<ManagedHandle>;
extern fn lyraNetControlAsync(kind: Int, socket: ManagedHandle, scoped: Bool): Task<ManagedHandle>;
extern fn lyraNetAcceptScoped(socket: ManagedHandle, owner: ManagedHandle): Task<ManagedHandle>;
extern fn lyraNetTransferAsync(kind: Int, socket: ManagedHandle, bytes: ManagedHandle): Task<ManagedHandle>;
extern fn lyraNetSendAsync(socket: ManagedHandle, bytes: ManagedHandle, host: String, port: Int, scope: Int): Task<ManagedHandle>;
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

/// Common full-duplex byte transport used by protocol implementations.
pub trait Transport {
    async fn readInto(destination: MutableByteView): ReadResult
    async fn writeSome(source: ByteView): Result<Int, TransferFailure>
    async fn shutdownWrite(): Result<Unit, NetError>
    async fn close(): Unit
}

/// An acceptor for transports, with an independent closed state.
pub trait Listener {
    async fn acceptTransport(scope: ResourceScope): Result<dyn Transport, NetError>
    async fn close(): Unit
}

fn socketAddress(socket: ManagedHandle, peer: Bool): SocketAddress {
    SocketAddress(IpAddress(lyraNetEndpointHost(socket, peer)), lyraNetEndpointPort(socket, peer), lyraNetEndpointScope(socket, peer))
}

fn socketResult(operation: String, result: ManagedHandle): Result<ManagedHandle, NetError> {
    val status = lyraNetStatus(result)
    if status == 0 { Ok(lyraNetEndpoint(result)) } else { Err(netError(operation, status)) }
}

fn openSocket(kind: Int, address: SocketAddress, backlog: Int = 0, scoped: Bool = false): Task<ManagedHandle> {
    lyraNetOpenAsync(kind, address.ip.toString(), address.port, address.scopeId, backlog, scoped)
}

async fn closeSocket(socket: ManagedHandle): Unit {
    val _ = await lyraNetControlAsync(closeOp, socket, false)
}

/// A TCP connection. One read and one write may be in flight simultaneously.
pub class TcpConnection {
    val socket: ManagedHandle
    /// Name of the original dial target, when resolved by name.
    pub val serverName: String?
    init(socket: ManagedHandle, serverName: String? = None) { this.socket = socket; this.serverName = serverName }

    pub fn localAddress(): SocketAddress { socketAddress(socket, false) }
    pub fn peerAddress(): SocketAddress { socketAddress(socket, true) }

    pub async fn readInto(destination: MutableByteView): ReadResult {
        val result = await lyraNetTransferAsync(readOp, socket, destination.nativeHandle())
        val status = lyraNetStatus(result)
        if status == 0 { ReadResult.Data(lyraNetCount(result)) }
        else if lyraNetEof(status) { ReadResult.End(lyraNetCount(result)) }
        else { ReadResult.Failed(lyraNetCount(result), Error(netError("TCP read", status))) }
    }

    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        val result = await lyraNetTransferAsync(writeOp, socket, source.nativeHandle())
        val status = lyraNetStatus(result)
        val count = lyraNetCount(result)
        if status == 0 { Ok(count) }
        else { Err(TransferFailure(count, Error(netError("TCP write", status)), uncertain: lyraNetUncertain(result))) }
    }

    /// Send FIN after accepted writes. The read half remains available.
    pub async fn shutdownWrite(): Result<Unit, NetError> {
        val result = await lyraNetControlAsync(shutdownOp, socket, false)
        val status = lyraNetStatus(result)
        if status == 0 { Ok({}) } else { Err(netError("TCP shutdown", status)) }
    }

    pub async fn close(): Unit { await closeSocket(socket) }
}

pub class TcpListener {
    val socket: ManagedHandle
    init(socket: ManagedHandle) { this.socket = socket }

    pub fn localAddress(): SocketAddress { socketAddress(socket, false) }

    pub async fn accept(): Result<TcpConnection, NetError> {
        val result = await lyraNetControlAsync(acceptOp, socket, false)
        Ok(TcpConnection(socketResult("TCP accept", result)?))
    }

    pub async fn acceptTransport(scope: ResourceScope): Result<dyn Transport, NetError> {
        val result = await lyraNetAcceptScoped(socket, scope.nativeHandle())
        val connection = TcpConnection(socketResult("TCP accept", result)?)
        Ok(connection as dyn Transport)
    }

    pub async fn withAccepted<T>(body: (TcpConnection) -> Task<T>): Result<T, NetError> {
        val result = await lyraNetControlAsync(acceptOp, socket, true)
        val connection = TcpConnection(socketResult("TCP accept", result)?)
        Ok(await body(connection))
    }

    pub async fn close(): Unit { await closeSocket(socket) }
}

/// Listen on an IPv4 or IPv6 address. Port zero allocates a port.
pub async fn listenTcp(address: SocketAddress, backlog: Int = 128): Result<TcpListener, NetError> {
    val opened = await openSocket(listenOp, address, backlog)
    Ok(TcpListener(socketResult("TCP listen", opened)?))
}

pub async fn withTcpListener<T>(address: SocketAddress, body: (TcpListener) -> Task<T>, backlog: Int = 128): Result<T, NetError> {
    val opened = await openSocket(listenOp, address, backlog, scoped: true)
    val listener = TcpListener(socketResult("TCP listen", opened)?)
    Ok(await body(listener))
}

async fn connect<T>(target: Endpoint, resolver: dyn Resolver, body: (TcpConnection) -> Task<T>, scoped: Bool): Result<T, NetError> {
    val name: String? = match target { Host(host, _) => Some(host), Address(_) => None }
    val candidates: List<SocketAddress> = match target {
        Host(host, port) => await resolver.resolve(host, port)?,
        Address(address) => [address],
    }
    var last = NetError("TCP dial", "resolver returned no addresses")
    for candidate in candidates {
        val opened = await openSocket(dialOp, candidate, scoped: scoped)
        match socketResult("TCP dial", opened) {
            Ok(socket) => { return Ok(await body(TcpConnection(socket, name))) },
            Err(error) => { last = error },
        }
    }
    Err(last)
}

pub fn dialTcp(target: Endpoint, resolver: dyn Resolver = SystemResolver() as dyn Resolver): Task<Result<TcpConnection, NetError>> {
    connect<TcpConnection>(target, resolver, async (connection: TcpConnection): TcpConnection => { connection }, false)
}

pub fn withTcp<T>(target: Endpoint, body: (TcpConnection) -> Task<T>, resolver: dyn Resolver = SystemResolver() as dyn Resolver): Task<Result<T, NetError>> {
    connect<T>(target, resolver, body, true)
}

pub struct Datagram(pub val source: SocketAddress, pub val count: Int, pub val truncated: Bool)

/// A UDP socket whose operations preserve datagram boundaries.
pub class UdpSocket {
    val socket: ManagedHandle
    init(socket: ManagedHandle) { this.socket = socket }

    pub fn localAddress(): SocketAddress { socketAddress(socket, false) }

    pub async fn receive(destination: MutableByteView): Result<Datagram, NetError> {
        val result = await lyraNetTransferAsync(receiveOp, socket, destination.nativeHandle())
        val status = lyraNetStatus(result)
        if status != 0 { return Err(netError("UDP receive", status)) }
        val source = SocketAddress(IpAddress(lyraNetAddressHost(result)), lyraNetAddressPort(result), lyraNetAddressScope(result))
        Ok(Datagram(source, lyraNetCount(result), lyraNetTruncated(result)))
    }

    pub async fn send(source: ByteView, destination: SocketAddress): Result<Unit, NetError> {
        val result = await lyraNetSendAsync(socket, source.nativeHandle(), destination.ip.toString(), destination.port, destination.scopeId)
        val status = lyraNetStatus(result)
        if status == 0 { Ok({}) } else { Err(netError("UDP send", status)) }
    }

    pub async fn close(): Unit { await closeSocket(socket) }
}

pub async fn bindUdp(address: SocketAddress): Result<UdpSocket, NetError> {
    val opened = await openSocket(bindUdpOp, address)
    Ok(UdpSocket(socketResult("UDP bind", opened)?))
}

pub async fn withUdpSocket<T>(address: SocketAddress, body: (UdpSocket) -> Task<T>): Result<T, NetError> {
    val opened = await openSocket(bindUdpOp, address, scoped: true)
    val socket = UdpSocket(socketResult("UDP bind", opened)?)
    Ok(await body(socket))
}
