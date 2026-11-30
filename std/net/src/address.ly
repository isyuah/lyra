import std.text.{StringOps}

extern fn lyraNetCanonicalIp(spelling: String): String;
extern fn lyraNetErrorText(status: Int): String;
extern fn lyraNetErrorKind(status: Int): Int;
extern fn lyraNetResolveAsync(host: String, port: Int): Task<ManagedHandle>;
extern fn lyraNetResolveStatus(result: ManagedHandle): Int;
extern fn lyraNetResolveCount(result: ManagedHandle): Int;
extern fn lyraNetResolveHost(result: ManagedHandle, index: Int): String;
extern fn lyraNetResolveScope(result: ManagedHandle, index: Int): Int;

/// A failure at a network address, socket or transport boundary.
pub struct NetError(
    /// Operation that encountered the failure.
    pub val operation: String,
    /// Description supplied by the implementation.
    pub val detail: String,
    /// Native network error code, when available.
    pub val code: Int? = None,
    /// Portable failure category for callers that need to recover.
    pub val kind: NetErrorKind = NetErrorKind.Transport,
) {
    /// Describe the operation and its failure.
    pub fn message(): String { operation + ": " + detail }
}

/// Portable categories shared by sockets and user-defined transports.
pub enum NetErrorKind {
    /// A transport, protocol or resolver operation failed.
    Transport,
    /// The requested resource has closed.
    Closed,
    /// Another operation is using the resource or buffer range.
    Busy,
    /// An address, option or other argument is invalid.
    Invalid,
    /// A peer was rejected during connection negotiation. A listener may continue accepting.
    Handshake,
    /// The peer ended the underlying transport before the required protocol ending.
    Truncated,
}

fn netError(operation: String, status: Int): NetError {
    val kind = match lyraNetErrorKind(status) {
        1 => NetErrorKind.Closed,
        2 => NetErrorKind.Busy,
        3 => NetErrorKind.Invalid,
        _ => NetErrorKind.Transport,
    }
    NetError(operation, lyraNetErrorText(status), Some(status), kind)
}

/// A canonical IPv4 or IPv6 address. IPv6 scope belongs to `SocketAddress`.
pub struct IpAddress(val spelling: String) {
    /// Parse a numeric IPv4 or IPv6 address without resolving a hostname.
    pub static fn parse(text: String): Result<IpAddress, NetError> {
        val address = lyraNetCanonicalIp(text)
        if address == "" { Err(NetError("IP address", "expected a numeric IPv4 or IPv6 address", kind: NetErrorKind.Invalid)) }
        else { Ok(IpAddress(address)) }
    }

    /// Whether the address is IPv6.
    pub fn isV6(): Bool { spelling.contains(":") }
    /// Format the address in canonical numeric notation.
    pub fn toString(): String { spelling }
}

/// Numeric endpoint including its port and optional IPv6 interface scope.
pub struct SocketAddress(
    /// IPv4 or IPv6 address.
    pub val ip: IpAddress,
    /// Socket port. A bind operation can use zero to request an ephemeral port.
    pub val port: Int,
    /// Interface scope for scoped IPv6 addresses. Zero means unspecified.
    pub val scopeId: Int = 0,
) {
    /// Format an endpoint with its port, bracketing IPv6 addresses.
    pub fn toString(): String {
        val host = ip.toString()
        if ip.isV6() {
            val scope = if scopeId == 0 { "" } else { "%${scopeId}" }
            "[${host}${scope}]:${port}"
        } else { "${host}:${port}" }
    }
}

/// An address ready for dial or a host name which can resolve to multiple addresses.
pub enum Endpoint {
    /// Dial a numeric socket address directly.
    Address(SocketAddress),
    /// Resolve a hostname and use the given port for its candidates.
    Host(String, Int),
}

/// Supplies ordered socket candidates for hostname-based connections.
pub trait Resolver {
    /// Resolve `host` for the requested `port` under the caller's task deadline.
    async fn resolve(host: String, port: Int): Result<List<SocketAddress>, NetError>
}

/// Uses the operating system's configured name resolver.
pub class SystemResolver {
    /// Construct a resolver using the system configuration.
    pub init() {}

    /// Return IPv4 and IPv6 candidates in system order.
    pub async fn resolve(host: String, port: Int): Result<List<SocketAddress>, NetError> {
        val result = await lyraNetResolveAsync(host, port)
        val status = lyraNetResolveStatus(result)
        if status != 0 { return Err(netError("resolve", status)) }
        val addresses: List<SocketAddress> = []
        for index in 0..<lyraNetResolveCount(result) {
            addresses.add(SocketAddress(IpAddress(lyraNetResolveHost(result, index)), port, lyraNetResolveScope(result, index)))
        }
        Ok(addresses)
    }
}
