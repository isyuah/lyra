import std.text.{StringOps}

extern fn lyraUrlParse(text: String): ManagedHandle;
extern fn lyraUrlValid(url: ManagedHandle): Bool;
extern fn lyraUrlHas(url: ManagedHandle, part: Int): Bool;
extern fn lyraUrlPart(url: ManagedHandle, part: Int): String;
extern fn lyraUrlText(url: ManagedHandle): String;
extern fn lyraUrlResolve(base: ManagedHandle, reference: ManagedHandle): String;
extern fn lyraUrlNormalize(url: ManagedHandle): String;
extern fn lyraUrlDecode(text: String, form: Bool): ManagedHandle;
extern fn lyraUrlDecodeValid(value: ManagedHandle): Bool;
extern fn lyraUrlDecodeBytes(value: ManagedHandle): Bytes;
extern fn lyraUrlEncode(bytes: Bytes, form: Bool): String;

pub struct UrlError(pub val detail: String) {
    pub fn message(): String { detail }
}

/// An ordered query field. Absence of `=` differs from an empty value.
pub struct QueryField(pub val key: Bytes, pub val value: Bytes?)

/// Decode a component as bytes. With `form`, raw `+` represents space.
pub fn percentDecode(text: String, form: Bool = false): Result<Bytes, UrlError> {
    val result = lyraUrlDecode(text, form)
    if lyraUrlDecodeValid(result) { Ok(lyraUrlDecodeBytes(result)) }
    else { Err(UrlError("invalid percent escape")) }
}

/// Encode the bytes of one component, retaining RFC 3986 unreserved characters.
pub fn percentEncode(bytes: Bytes, form: Bool = false): String { lyraUrlEncode(bytes, form) }

/// An RFC 3986 URI or relative reference with the original spelling retained.
pub class Url {
    val handle: ManagedHandle
    init(handle: ManagedHandle) { this.handle = handle }

    pub static fn parse(text: String): Result<Url, UrlError> {
        val handle = lyraUrlParse(text)
        if lyraUrlValid(handle) { Ok(Url(handle)) }
        else { Err(UrlError("invalid URL reference")) }
    }

    fn part(index: Int): String? {
        if lyraUrlHas(handle, index) { Some(lyraUrlPart(handle, index)) } else { None }
    }

    pub fn scheme(): String? { part(0) }
    pub fn authority(): String? { part(1) }
    pub fn path(): String { lyraUrlPart(handle, 2) }
    pub fn query(): String? { part(3) }
    pub fn fragment(): String? { part(4) }
    pub fn userInfo(): String? { part(5) }
    /// Host without brackets around an IPv6 literal.
    pub fn host(): String? { part(6) }
    /// The raw port, including an explicitly empty port.
    pub fn port(): String? { part(7) }
    pub fn toString(): String { lyraUrlText(handle) }

    pub fn resolve(reference: Url): Result<Url, UrlError> {
        if scheme() == None { return Err(UrlError("URL resolution requires an absolute base")) }
        Url.parse(lyraUrlResolve(handle, reference.handle))
    }

    /// Normalize RFC 3986 case, percent escapes and absolute dot segments.
    pub fn normalized(): Url { Url.parse(lyraUrlNormalize(handle)).unwrap() }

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

    pub fn queryFields(form: Bool = false): List<QueryField> {
        val fields: List<QueryField> = []
        if let Some(raw) = query() {
            if raw == "" { return fields }
            for field in raw.split("&") {
                if let Some(index) = field.indexOf("=") {
                    val key = percentDecode(field.substring(0, index), form).unwrap()
                    val value = percentDecode(field.substring(index + 1), form).unwrap()
                    fields.add(QueryField(key, Some(value)))
                } else { fields.add(QueryField(percentDecode(field, form).unwrap(), None)) }
            }
        }
        fields
    }
}
