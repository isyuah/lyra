import std.text.{StringOps}

extern fn lyraNetCanonicalIp(spelling: String): String;
extern fn lyraNetErrorText(status: Int): String;
extern fn lyraNetResolveAsync(host: String, port: Int): Task<ManagedHandle>;
extern fn lyraNetResolveStatus(result: ManagedHandle): Int;
extern fn lyraNetResolveCount(result: ManagedHandle): Int;
extern fn lyraNetResolveHost(result: ManagedHandle, index: Int): String;
extern fn lyraNetResolveScope(result: ManagedHandle, index: Int): Int;

pub struct NetError(pub val operation: String, pub val detail: String, pub val code: Int? = None) {
    pub fn message(): String { operation + ": " + detail }
}

fn netError(operation: String, status: Int): NetError {
    NetError(operation, lyraNetErrorText(status), Some(status))
}

/// A canonical IPv4 or IPv6 address. IPv6 scope belongs to `SocketAddress`.
pub struct IpAddress(val spelling: String) {
    pub static fn parse(text: String): Result<IpAddress, NetError> {
        val address = lyraNetCanonicalIp(text)
        if address == "" { Err(NetError("IP address", "expected a numeric IPv4 or IPv6 address")) }
        else { Ok(IpAddress(address)) }
    }

    pub fn isV6(): Bool { spelling.contains(":") }
    pub fn toString(): String { spelling }
}

pub struct SocketAddress(pub val ip: IpAddress, pub val port: Int, pub val scopeId: Int = 0) {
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
    Address(SocketAddress),
    Host(String, Int),
}

pub trait Resolver {
    async fn resolve(host: String, port: Int): Result<List<SocketAddress>, NetError>
}

pub class SystemResolver {
    pub init() {}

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
