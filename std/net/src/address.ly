import std.text.{StringOps}

extern fn lyraNetCanonicalIp(spelling: String): String;
extern fn lyraNetIpFromBytes(bytes: Bytes): String;
extern fn lyraNetIpBytes(spelling: String): Bytes;
extern fn lyraNetMaskedIp(spelling: String, prefixLength: Int): String;
extern fn lyraNetInterfaces(): ManagedHandle;
extern fn lyraNetInterfacesStatus(result: ManagedHandle): Int;
extern fn lyraNetInterfacesCount(result: ManagedHandle): Int;
extern fn lyraNetInterfaceName(result: ManagedHandle, index: Int): String;
extern fn lyraNetInterfaceHost(result: ManagedHandle, index: Int): String;
extern fn lyraNetInterfaceScope(result: ManagedHandle, index: Int): Int;
extern fn lyraNetInterfacePrefix(result: ManagedHandle, index: Int): Int;
extern fn lyraNetInterfaceInternal(result: ManagedHandle, index: Int): Bool;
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
    /// The host or transport cannot provide this operation.
    Unsupported,
}

fn netError(operation: String, status: Int): NetError {
    val kind = match lyraNetErrorKind(status) {
        1 => NetErrorKind.Closed,
        2 => NetErrorKind.Busy,
        3 => NetErrorKind.Invalid,
        4 => NetErrorKind.Unsupported,
        _ => NetErrorKind.Transport,
    }
    NetError(operation, lyraNetErrorText(status), Some(status), kind)
}

fn invalidAddress(operation: String, detail: String): NetError { NetError(operation, detail, kind: NetErrorKind.Invalid) }

fn unsignedAddressPart(text: String, upper: Int): Int? {
    val bytes = text.toBytes()
    if bytes.size == 0 { return None }
    var value = 0
    for index in 0..<bytes.size {
        val byte: Int = bytes[index]
        if byte < 48 || byte > 57 { return None }
        if value > upper / 10 { return None }
        value = value * 10 + byte - 48
        if value > upper { return None }
    }
    Some(value)
}

/// A canonical IPv4 or IPv6 address. IPv6 scope belongs to `SocketAddress`.
pub struct IpAddress(val spelling: String) {
    /// Parse a numeric IPv4 or IPv6 address without resolving a hostname.
    pub static fn parse(text: String): Result<IpAddress, NetError> {
        val address = lyraNetCanonicalIp(text)
        if address == "" { Err(NetError("IP address", "expected a numeric IPv4 or IPv6 address", kind: NetErrorKind.Invalid)) }
        else { Ok(IpAddress(address)) }
    }

    /// Convert 4 IPv4 or 16 IPv6 octets in network order to an address.
    pub static fn fromBytes(bytes: Bytes): Result<IpAddress, NetError> {
        val spelling = lyraNetIpFromBytes(bytes)
        if spelling == "" { Err(invalidAddress("IP address", "expected 4 or 16 address octets")) }
        else { Ok(IpAddress(spelling)) }
    }

    /// Return the IPv4 or IPv6 address in network byte order.
    pub fn bytes(): Bytes { lyraNetIpBytes(spelling) }

    /// Whether the address is IPv6.
    pub fn isV6(): Bool { spelling.contains(":") }
    /// Whether the address is in IPv4 or IPv6 multicast space.
    pub fn isMulticast(): Bool {
        val first = bytes()[0]
        if isV6() { first == 0xFF } else { first >= 224 && first <= 239 }
    }
    /// Format the address in canonical numeric notation.
    pub fn toString(): String { spelling }
}

/// A CIDR network. Its address stores the prefix with the host bits cleared.
pub struct IpPrefix(
    /// Numeric network address with the host bits cleared when parsed or masked.
    pub val network: IpAddress,
    /// Number of leading network bits, up to 32 for IPv4 or 128 for IPv6.
    pub val length: Int,
) {
    /// Validate the prefix length and clear all host bits.
    pub static fn fromAddress(address: IpAddress, length: Int): Result<IpPrefix, NetError> {
        val masked = lyraNetMaskedIp(address.toString(), length)
        if masked == "" { Err(invalidAddress("CIDR", "prefix length exceeds the address width")) }
        else { Ok(IpPrefix(IpAddress(masked), length)) }
    }

    /// Parse an IPv4 or IPv6 CIDR network.
    pub static fn parse(text: String): Result<IpPrefix, NetError> {
        val pieces = text.split("/")
        if pieces.size != 2 { return Err(invalidAddress("CIDR", "expected an address and prefix length")) }
        val bits = unsignedAddressPart(pieces[1], 128) ?? 129
        IpPrefix.fromAddress(IpAddress.parse(pieces[0])?, bits)
    }

    /// Test membership within the same IP address family.
    pub fn contains(address: IpAddress): Bool {
        network.isV6() == address.isV6() && lyraNetMaskedIp(address.toString(), length) == network.toString()
    }

    /// Format the canonical network address with its prefix length.
    pub fn toString(): String { "${network}/${length}" }
}

/// A unicast address assigned to an operating system network interface.
pub struct InterfaceAddress(
    /// Interface name reported by the operating system.
    pub val name: String,
    /// IPv4 or IPv6 address assigned to this interface.
    pub val ip: IpAddress,
    /// Network computed from the address and the operating system's netmask.
    pub val prefix: IpPrefix,
    /// Numeric interface scope for a scoped IPv6 address. Zero means unspecified.
    pub val scopeId: Int,
    /// Whether the operating system marks the interface as internal, such as loopback.
    pub val internal: Bool,
)

/// List interface addresses using the operating system's interface names and order.
pub fn interfaceAddresses(): Result<FrozenList<InterfaceAddress>, NetError> {
    val result = lyraNetInterfaces()
    val status = lyraNetInterfacesStatus(result)
    if status != 0 { return Err(netError("network interfaces", status)) }
    val entries: List<InterfaceAddress> = []
    for index in 0..<lyraNetInterfacesCount(result) {
        val ip = IpAddress(lyraNetInterfaceHost(result, index))
        val prefix = IpPrefix.fromAddress(ip, lyraNetInterfacePrefix(result, index))?
        entries.add(InterfaceAddress(lyraNetInterfaceName(result, index), ip, prefix,
            lyraNetInterfaceScope(result, index), lyraNetInterfaceInternal(result, index)))
    }
    Ok(FrozenList(entries))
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
    /// Parse `IPv4:port` or `[IPv6%scopeId]:port`, with an optional numeric IPv6 scope.
    pub static fn parse(text: String): Result<SocketAddress, NetError> {
        val pieces = addressParts(text)?
        val scoped = pieces.host.split("%")
        val invalid = invalidAddress("socket address", "invalid IPv6 scope or address family")
        if scoped.size > 2 { return Err(invalid) }
        val address = IpAddress.parse(scoped[0])?
        if address.isV6() != pieces.bracketed || (scoped.size == 2 && !address.isV6()) { return Err(invalid) }
        if scoped.size == 1 { return Ok(SocketAddress(address, pieces.port)) }
        match unsignedAddressPart(scoped[1], 4294967295) {
            Some(scope) => Ok(SocketAddress(address, pieces.port, scope)),
            None => Err(invalid),
        }
    }

    /// Format an endpoint with its port, bracketing IPv6 addresses.
    pub fn toString(): String {
        val host = ip.toString()
        if ip.isV6() {
            val scope = if scopeId == 0 { "" } else { "%${scopeId}" }
            "[${host}${scope}]:${port}"
        } else { "${host}:${port}" }
    }
}

struct AddressParts(val host: String, val port: Int, val bracketed: Bool)

fn addressParts(text: String): Result<AddressParts, NetError> {
    val invalid = invalidAddress("endpoint", "expected host:port or [IPv6]:port")
    val bracketed = text.startsWith("[")
    val delimiter = if bracketed { "]:" } else { ":" }
    val parts = text.split(delimiter)
    if parts.size != 2 { return Err(invalid) }
    val host = if bracketed { parts[0].substring(1) } else { parts[0] }
    if host == "" { return Err(invalid) }
    match unsignedAddressPart(parts[1], 65535) {
        Some(port) => Ok(AddressParts(host, port, bracketed)),
        None => Err(invalid),
    }
}

/// An address ready for dial or a host name which can resolve to multiple addresses.
pub enum Endpoint {
    /// Dial a numeric socket address directly.
    Address(SocketAddress),
    /// Resolve a hostname and use the given port for its candidates.
    Host(String, Int),
}

/// Parse a numeric endpoint or canonicalize a Unicode DNS name with a port.
pub fn parseEndpoint(text: String): Result<Endpoint, NetError> {
    val parts = addressParts(text)?
    if parts.bracketed { return Ok(Endpoint.Address(SocketAddress.parse(text)?)) }
    if let Ok(ip) = IpAddress.parse(parts.host) { return Ok(Endpoint.Address(SocketAddress(ip, parts.port))) }
    Ok(Endpoint.Host(domainToAscii(parts.host)?, parts.port))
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
        val name = if host.contains(":") { host } else { domainToAscii(host)? }
        val result = await lyraNetResolveAsync(name, port)
        val status = lyraNetResolveStatus(result)
        if status != 0 { return Err(netError("resolve", status)) }
        val addresses: List<SocketAddress> = []
        for index in 0..<lyraNetResolveCount(result) {
            addresses.add(SocketAddress(IpAddress(lyraNetResolveHost(result, index)), port, lyraNetResolveScope(result, index)))
        }
        Ok(addresses)
    }
}
