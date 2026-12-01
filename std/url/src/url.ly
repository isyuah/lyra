import std.io.{ByteBuffer, ByteView}
import std.net.{domainToAscii}
import std.text.{StringOps}

extern fn lyraUrlParse(text: String, originForm: Bool): ManagedHandle;
extern fn lyraUrlValid(url: ManagedHandle): Bool;
extern fn lyraUrlHas(url: ManagedHandle, part: Int): Bool;
extern fn lyraUrlPart(url: ManagedHandle, part: Int): String;
extern fn lyraUrlText(url: ManagedHandle): String;
extern fn lyraUrlResolve(base: ManagedHandle, reference: ManagedHandle): String;
extern fn lyraUrlNormalize(url: ManagedHandle): String;
extern fn lyraUrlReplace(url: ManagedHandle, path: String, query: String, hasQuery: Bool): String;
extern fn lyraUrlDecode(text: String, form: Bool): ManagedHandle;
extern fn lyraUrlDecodeValid(value: ManagedHandle): Bool;
extern fn lyraUrlDecodeBytes(value: ManagedHandle): Bytes;
extern fn lyraUrlEncode(bytes: Bytes, form: Bool): String;

/// Invalid URL syntax, percent escaping or reference resolution.
pub struct UrlError(
    /// Human-readable reason the operation failed.
    pub val detail: String,
) {
    /// Describe the URL error.
    pub fn message(): String { detail }
}

/// An ordered query field. Absence of `=` differs from an empty value.
pub struct QueryField(
    /// Decoded bytes before the first `=` in the field.
    pub val key: Bytes,
    /// Decoded value, absent when the field has no `=`.
    pub val value: Bytes?,
)

/// Decode a component as bytes. With `form`, raw `+` represents space.
pub fn percentDecode(text: String, form: Bool = false): Result<Bytes, UrlError> {
    val result = lyraUrlDecode(text, form)
    if lyraUrlDecodeValid(result) { Ok(lyraUrlDecodeBytes(result)) }
    else { Err(UrlError("invalid percent escape")) }
}

/// Encode the bytes of one component, retaining RFC 3986 unreserved characters.
pub fn percentEncode(bytes: Bytes, form: Bool = false): String { lyraUrlEncode(bytes, form) }

fn joinEncoded(parts: List<String>, separator: Bytes): String {
    if parts.size == 0 { return "" }
    var size = (parts.size - 1) * separator.size
    for part in parts { size += part.byteSize }
    val buffer = ByteBuffer(size)
    val delimiter = ByteView.of(separator)
    var offset = 0
    for index in 0..<parts.size {
        if index > 0 {
            buffer.writable(offset, offset + delimiter.size).copyFrom(delimiter).unwrap()
            offset += delimiter.size
        }
        val part = ByteView.of(parts[index].toBytes())
        buffer.writable(offset, offset + part.size).copyFrom(part).unwrap()
        offset += part.size
    }
    buffer.view().snapshot().unwrap().toString().unwrap()
}

/// Serialize query fields in order. An absent value omits `=`; empty bytes keep it.
pub fn encodeQuery(fields: FrozenList<QueryField>, form: Bool = false): String {
    val parts: List<String> = []
    for field in fields {
        val name = percentEncode(field.key, form)
        parts.add(if let Some(value) = field.value { name + "=" + percentEncode(value, form) } else { name })
    }
    joinEncoded(parts, b"&")
}

/// Decode query or form fields without folding duplicates or interpreting UTF-8.
pub fn decodeQuery(text: String, form: Bool = false): Result<List<QueryField>, UrlError> {
    val fields: List<QueryField> = []
    if text == "" { return Ok(fields) }
    for field in text.split("&") {
        if let Some(index) = field.indexOf("=") {
            fields.add(QueryField(percentDecode(field.substring(0, index), form)?, Some(percentDecode(field.substring(index + 1), form)?)))
        } else { fields.add(QueryField(percentDecode(field, form)?, None)) }
    }
    Ok(fields)
}

fn encodePath(segments: FrozenList<Bytes>, absolute: Bool): String {
    val spellings: List<String> = []
    for segment in segments { spellings.add(percentEncode(segment)) }
    val path = joinEncoded(spellings, b"/")
    if absolute { "/" + path } else { path }
}

/// An RFC 3986 URI or relative reference with the original spelling retained.
pub class Url {
    val handle: ManagedHandle
    val originForm: Bool
    init(handle: ManagedHandle, originForm: Bool) { this.handle = handle; this.originForm = originForm }

    /// With `originForm`, a leading double slash belongs to the HTTP path.
    pub static fn parse(text: String, originForm: Bool = false): Result<Url, UrlError> {
        val handle = lyraUrlParse(text, originForm)
        if lyraUrlValid(handle) { Ok(Url(handle, originForm)) }
        else { Err(UrlError("invalid URL reference")) }
    }

    /// Build an absolute URL from a Unicode DNS name or an unbracketed IPv6 literal, with decoded path segments.
    /// An absent query differs from an empty list of fields, which writes the `?` delimiter.
    pub static fn absolute(scheme: String, host: String, port: Int? = None,
        segments: FrozenList<Bytes> = FrozenList<Bytes>([]), query: FrozenList<QueryField>? = None,
        fragment: Bytes? = None): Result<Url, UrlError> {
        if host == "" || host.startsWith("[") { return Err(UrlError("expected a host name or an unbracketed IPv6 address")) }
        val ascii = if host.contains(":") { host } else {
            match domainToAscii(host) { Ok(value) => value, Err(error) => { return Err(UrlError(error.detail)) } }
        }
        val authority = if ascii.contains(":") { "[${ascii}]" } else { ascii }
        val number = if let Some(value) = port {
            if value < 0 || value > 65535 { return Err(UrlError("URL port is out of range")) }
            ":${value}"
        } else { "" }
        val base = Url.parse("${scheme}://${authority}${number}")?
        val expectedPort = port.map { it.toString() }
        if base.scheme() != Some(scheme) || base.host() != Some(ascii) || base.userInfo() != None ||
            base.path() != "" || base.query() != None || base.fragment() != None || base.port() != expectedPort {
            return Err(UrlError("invalid URL scheme or host component"))
        }
        val path = if segments.size == 0 { "" } else { encodePath(segments, true) }
        val search = if let Some(fields) = query { "?" + encodeQuery(fields) } else { "" }
        val anchor = if let Some(bytes) = fragment { "#" + percentEncode(bytes) } else { "" }
        Url.parse(base.toString() + path + search + anchor)
    }

    /// Replace the decoded path segments, preserving the original query, authority and fragment spelling.
    pub fn withPathSegments(segments: FrozenList<Bytes>, absolute: Bool = true): Result<Url, UrlError> {
        if !absolute && (originForm || (this.authority() != None && segments.size != 0)) {
            return Err(UrlError("an authority or origin-form request requires an absolute path"))
        }
        val replacement = encodePath(segments, absolute)
        if !originForm && this.authority() == None && replacement.startsWith("//") {
            return Err(UrlError("an absolute path cannot start with an authority delimiter"))
        }
        val raw = query()
        Url.parse(lyraUrlReplace(handle, replacement, raw ?? "", raw != None), originForm)
    }

    /// Replace the query with ordered fields. `None` removes the query delimiter.
    pub fn withQuery(fields: FrozenList<QueryField>?, form: Bool = false): Result<Url, UrlError> {
        val text = if let Some(values) = fields { encodeQuery(values, form) } else { "" }
        Url.parse(lyraUrlReplace(handle, path(), text, fields != None), originForm)
    }

    /// Replace the fragment with percent-encoded bytes. `None` removes the delimiter.
    pub fn withFragment(fragment: Bytes?): Result<Url, UrlError> {
        val original = toString()
        val prefix = if let Some(index) = original.indexOf("#") { original.substring(0, index) } else { original }
        val suffix = if let Some(value) = fragment { "#" + percentEncode(value) } else { "" }
        Url.parse(prefix + suffix, originForm)
    }

    fn part(index: Int): String? {
        if lyraUrlHas(handle, index) { Some(lyraUrlPart(handle, index)) } else { None }
    }

    /// Original scheme spelling, when the reference is absolute.
    pub fn scheme(): String? { part(0) }
    /// Whether the reference has a scheme.
    pub fn isAbsolute(): Bool { scheme() != None }
    /// Original user information, host and port together, when present.
    pub fn authority(): String? { part(1) }
    /// Original path, including percent escapes and slash boundaries.
    pub fn path(): String { lyraUrlPart(handle, 2) }
    /// Original query text without the `?` delimiter.
    pub fn query(): String? { part(3) }
    /// Original fragment text without the `#` delimiter.
    pub fn fragment(): String? { part(4) }
    /// Original user information without the `@` delimiter.
    pub fn userInfo(): String? { part(5) }
    /// Host without brackets around an IPv6 literal.
    pub fn host(): String? { part(6) }
    /// The raw port, including an explicitly empty port.
    pub fn port(): String? { part(7) }
    /// Render the reference with its original spelling.
    pub fn toString(): String { lyraUrlText(handle) }

    /// Resolve `reference` against this absolute base using the RFC 3986 algorithm.
    pub fn resolve(reference: Url): Result<Url, UrlError> {
        if !isAbsolute() { return Err(UrlError("URL resolution requires an absolute base")) }
        Url.parse(lyraUrlResolve(handle, reference.handle))
    }

    /// Normalize RFC 3986 case, percent escapes and absolute dot segments.
    pub fn normalized(): Url { Url.parse(lyraUrlNormalize(handle), originForm).unwrap() }

    /// Split on raw slashes before decoding each path segment.
    pub fn pathSegments(): List<Bytes> {
        val segments: List<Bytes> = []
        val raw = path()
        if raw == "" { return segments }
        val relative = if raw.startsWith("/") { raw.substring(1, raw.size) } else { raw }
        for segment in relative.split("/") { segments.add(percentDecode(segment).unwrap()) }
        segments
    }

    /// Render the origin-form HTTP request target using the original path and query.
    pub fn requestTarget(): String {
        val raw = path()
        val target = if raw == "" { "/" } else { raw }
        if let Some(queryText) = query() { target + "?" + queryText } else { target }
    }

    /// Decode query fields in order, retaining duplicates. With `form`, raw `+` decodes to space.
    pub fn queryFields(form: Bool = false): List<QueryField> {
        decodeQuery(query() ?? "", form).unwrap()
    }
}
