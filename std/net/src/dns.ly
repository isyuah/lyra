import std.task.{remainingMs}

extern fn lyraDnsQuery(name: String, kind: Int, server: String, timeoutMs: Int): ManagedHandle;
extern fn lyraDnsStatus(reply: ManagedHandle): Int;
extern fn lyraDnsErrorKind(status: Int): Int;
extern fn lyraDnsErrorText(status: Int): String;
extern fn lyraDnsCount(reply: ManagedHandle): Int;
extern fn lyraDnsOwner(reply: ManagedHandle, index: Int): String;
extern fn lyraDnsTtl(reply: ManagedHandle, index: Int): Int;
extern fn lyraDnsKind(reply: ManagedHandle, index: Int): Int;
extern fn lyraDnsValue(reply: ManagedHandle, index: Int): Bytes;
extern fn lyraDnsPriority(reply: ManagedHandle, index: Int): Int;
extern fn lyraDnsWeight(reply: ManagedHandle, index: Int): Int;
extern fn lyraDnsPort(reply: ManagedHandle, index: Int): Int;
extern fn lyraDnsTextCount(reply: ManagedHandle, index: Int): Int;
extern fn lyraDnsText(reply: ManagedHandle, index: Int, segment: Int): Bytes;

/// Resource record kinds queried directly from a DNS server.
pub enum DnsType {
    /// A record for an IPv4 address.
    A,
    /// AAAA record for an IPv6 address.
    Aaaa,
    /// NS record naming an authoritative name server.
    Ns,
    /// CNAME record naming the canonical target of an alias.
    Cname,
    /// PTR record naming a target, commonly for reverse address lookup.
    Ptr,
    /// MX record for a mail exchanger and its preference.
    Mx,
    /// TXT record containing one or more byte strings.
    Txt,
    /// SRV record locating a named service.
    Srv,
}

/// Typed resource data in the answer section.
pub enum DnsValue {
    /// IPv4 address supplied by an A record.
    A(IpAddress),
    /// IPv6 address supplied by an AAAA record.
    Aaaa(IpAddress),
    /// Domain name of the authoritative name server.
    Ns(String),
    /// Canonical domain name that the alias points to.
    Cname(String),
    /// Target domain name from a pointer record.
    Ptr(String),
    /// Mail exchanger preference followed by its domain name. Lower preference numbers come first.
    Mx(Int, String),
    /// Original TXT segments in wire order. Segments can contain arbitrary bytes.
    Txt(FrozenList<Bytes>),
    /// Service priority, weight, transport port, and target domain name in that order.
    Srv(Int, Int, Int, String),
}

/// One answer record with the owner name and TTL in seconds.
pub struct DnsRecord(
    /// Resource record owner name as returned by the resolver.
    pub val name: String,
    /// Cache lifetime from the DNS answer, in seconds.
    pub val ttlSeconds: Int,
    /// Resource record data decoded according to the wire type.
    pub val value: DnsValue,
)

/// Distinguishes a nonexistent name, empty record set, timeout, and transport failures.
pub enum DnsErrorKind {
    /// The resolver reported that the queried name does not exist.
    NameNotFound,
    /// The resolver found no answer data of the requested type.
    NoData,
    /// The DNS operation exceeded its time budget.
    Timeout,
    /// The DNS server refused to answer the query.
    Refused,
    /// The name, address, timeout, or resolver input was invalid.
    Invalid,
    /// Other resolver failures, including transport and malformed replies.
    Resolver,
}

/// A DNS status with its native resolver code and optional detail.
pub struct DnsError(
    /// DNS failure category independent of the native status value.
    pub val kind: DnsErrorKind,
    /// Native resolver status. Zero is used for validation failures before querying.
    pub val code: Int,
    /// Human-readable resolver or validation diagnostic.
    pub val detail: String,
) {
    /// Return the stored resolver or validation diagnostic.
    pub fn message(): String { detail }
}

fn wireType(kind: DnsType): Int {
    match kind { A => 1, Ns => 2, Cname => 5, Ptr => 12, Mx => 15, Txt => 16, Aaaa => 28, Srv => 33 }
}

fn readDnsValue(reply: ManagedHandle, index: Int): DnsValue {
    val value = lyraDnsValue(reply, index)
    match lyraDnsKind(reply, index) {
        1 => DnsValue.A(IpAddress.fromBytes(value).unwrap()),
        2 => DnsValue.Ns(value.toString().unwrap()),
        5 => DnsValue.Cname(value.toString().unwrap()),
        12 => DnsValue.Ptr(value.toString().unwrap()),
        15 => DnsValue.Mx(lyraDnsPriority(reply, index), value.toString().unwrap()),
        16 => {
            val segments: List<Bytes> = []
            for segment in 0..<lyraDnsTextCount(reply, index) { segments.add(lyraDnsText(reply, index, segment)) }
            DnsValue.Txt(FrozenList(segments))
        },
        28 => DnsValue.Aaaa(IpAddress.fromBytes(value).unwrap()),
        33 => DnsValue.Srv(lyraDnsPriority(reply, index), lyraDnsWeight(reply, index), lyraDnsPort(reply, index), value.toString().unwrap()),
        _ => throw Exception("unexpected DNS record type"),
    }
}

/// Query the system DNS servers or an explicit server for answer records in wire order.
/// The query honors a shorter enclosing deadline and may include a `Cname` chain.
pub async fn queryDns(name: String, kind: DnsType, server: SocketAddress? = None,
    timeoutMs: Int = 5000): Result<FrozenList<DnsRecord>, DnsError> {
    if timeoutMs < 1 || timeoutMs > 2147483647 {
        return Err(DnsError(DnsErrorKind.Invalid, 0, "DNS timeout must be a positive number of milliseconds"))
    }
    if let Some(address) = server {
        if address.port < 1 || address.port > 65535 || address.scopeId < 0 || address.scopeId > 4294967295 ||
            (!address.ip.isV6() && address.scopeId != 0) {
            return Err(DnsError(DnsErrorKind.Invalid, 0, "invalid DNS server address"))
        }
    }
    val resolver = server.map { it.toString() } ?? ""
    val owner = lyraDomainToAscii(name, true)
    if owner == "" { return Err(DnsError(DnsErrorKind.Invalid, 0, "invalid DNS owner name")) }
    val reply = await blocking {
        val remaining = remainingMs()
        val budget = if remaining < 0 { timeoutMs } else { timeoutMs.min(remaining).max(1) }
        lyraDnsQuery(owner, wireType(kind), resolver, budget)
    }
    val status = lyraDnsStatus(reply)
    if status != 0 {
        val category = match lyraDnsErrorKind(status) {
            1 => DnsErrorKind.NameNotFound, 2 => DnsErrorKind.NoData, 3 => DnsErrorKind.Timeout,
            4 => DnsErrorKind.Refused, 5 => DnsErrorKind.Invalid, _ => DnsErrorKind.Resolver,
        }
        return Err(DnsError(category, status, lyraDnsErrorText(status)))
    }
    val records: List<DnsRecord> = []
    for index in 0..<lyraDnsCount(reply) {
        records.add(DnsRecord(lyraDnsOwner(reply, index), lyraDnsTtl(reply, index), readDnsValue(reply, index)))
    }
    Ok(FrozenList(records))
}
