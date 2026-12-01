import std.collections.{sortedBy}
import std.net.{IpAddress, domainToAscii}
import std.sync.{Mutex, withLock}
import std.text.{BytesOps, StringBuilder, StringOps}
import std.time.{Clock, Instant}
import std.url.{Url}

/// SameSite attribute of a Set-Cookie field.
pub enum CookieSameSite {
    /// Omit the attribute when writing. `CookieJar` treats it like `Lax` when sending.
    Default,
    /// Send only in a same-site request context.
    Strict,
    /// Also permit cross-site top-level navigation using a safe method.
    Lax,
    /// Write `SameSite=None` and allow cross-site requests. `CookieJar` requires `Secure`.
    Unrestricted,
}

/// Request context supplied by the caller when sending cookies.
pub enum CookieSiteContext {
    /// Request within the same site as the client context.
    SameSite,
    /// Cross-site top-level navigation with a safe HTTP method.
    CrossSiteSafeNavigation,
    /// Other cross-site requests, including subresources and unsafe methods.
    CrossSite,
}

fn cookieValue(value: String): Bool {
    val bytes = value.toBytes()
    for index in 0..<bytes.size {
        val byte = bytes[index]
        if byte < 0x21 || byte > 0x7E || byte == 0x22 || byte == 0x2C || byte == 0x3B || byte == 0x5C { return false }
    }
    true
}

fn cookieDomain(value: String): String? {
    val name = if value.startsWith(".") { value.substring(1) } else { value }
    match domainToAscii(name) {
        Ok(ascii) => if ascii.endsWith(".") { None } else { Some(ascii) },
        Err(_) => None,
    }
}

fn cookieAttribute(value: String): Bool {
    val bytes = value.toBytes()
    for index in 0..<bytes.size {
        if bytes[index] < 0x20 || bytes[index] > 0x7E || bytes[index] == 0x3B { return false }
    }
    true
}

fn checkedCookie(name: String, value: String): Bool { httpToken(name.toBytes()) && cookieValue(value) }

fn cookieMaxAge(value: String): Int? {
    if value.startsWith("-") { return unsignedDecimal(value.substring(1)).map { -it } }
    unsignedDecimal(value)
}

fn cookieTrim(value: String): String { trimHeader(value.toBytes()).toString().unwrap() }

/// Parsed attributes for a single Set-Cookie response field.
pub struct SetCookie(
    /// Case-sensitive HTTP token used as the cookie name.
    pub val name: String,
    /// Cookie value after removing optional surrounding quotes during parsing.
    pub val value: String,
    /// Explicit domain, normalized to ASCII by parsing. An absent domain selects the origin host.
    pub val domain: String? = None,
    /// Absolute request path scope. Absence uses the default computed from the origin path.
    pub val path: String? = None,
    /// Absolute expiration time, used by `CookieJar` when `Max-Age` is absent.
    pub val expires: Instant? = None,
    /// Relative lifetime in seconds. A nonpositive value expires the cookie immediately.
    pub val maxAgeSeconds: Int? = None,
    /// Restrict sending the cookie to HTTPS requests.
    pub val secure: Bool = false,
    /// Emit the `HttpOnly` attribute for clients that restrict script access.
    pub val httpOnly: Bool = false,
    /// Cross-site sending policy stored in the `SameSite` attribute.
    pub val sameSite: CookieSameSite = CookieSameSite.Default,
    /// Record or emit the `Partitioned` attribute. `CookieJar` declines partitioned cookies.
    pub val partitioned: Bool = false,
) {
    /// Parse one header value. Ignore unrecognized attributes and invalid optional date or age values.
    pub static fn parse(raw: Bytes, now: Instant = Clock.now().instant()): Result<SetCookie, HttpError> {
        val invalid = headerMalformed("Set-Cookie", "invalid cookie name or value")
        val source = match raw.toString() { Some(text) => text, None => { return Err(invalid) } }
        val parts = source.split(";")
        val first = match parts[0].indexOf("=") { Some(index) => index, None => { return Err(invalid) } }
        val name = cookieTrim(parts[0].substring(0, first))
        val spelling = cookieTrim(parts[0].substring(first + 1))
        val value = if spelling.size >= 2 && spelling.startsWith("\"") && spelling.endsWith("\"") {
            spelling.substring(1, spelling.size - 1)
        } else { spelling }
        if !checkedCookie(name, value) { return Err(invalid) }

        var domain: String? = None
        var path: String? = None
        var expires: Instant? = None
        var maxAge: Int? = None
        var secure = false
        var httpOnly = false
        var sameSite = CookieSameSite.Default
        var partitioned = false
        for index in 1..<parts.size {
            val field = parts[index]
            val separator = field.indexOf("=") ?? field.size
            val key = cookieTrim(field.substring(0, separator))
            val text = if separator == field.size { "" } else { cookieTrim(field.substring(separator + 1)) }
            match lowerAsciiName(key.toBytes()) {
                "domain" => {
                    if text != "" {
                        domain = cookieDomain(text)
                        if domain == None { return Err(headerMalformed("Set-Cookie", "invalid Domain attribute")) }
                    }
                },
                "path" => { path = if text.startsWith("/") && cookieAttribute(text) { Some(text) } else { None } },
                "expires" => { if let Ok(time) = parseHttpDate(text, now) { expires = Some(time) } },
                "max-age" => { if let Some(age) = cookieMaxAge(text) { maxAge = Some(age) } },
                "secure" => { secure = true },
                "httponly" => { httpOnly = true },
                "partitioned" => { partitioned = true },
                "samesite" => {
                    sameSite = match lowerAsciiName(text.toBytes()) {
                        "strict" => CookieSameSite.Strict,
                        "lax" => CookieSameSite.Lax,
                        "none" => CookieSameSite.Unrestricted,
                        _ => CookieSameSite.Default,
                    }
                },
                _ => {},
            }
        }
        Ok(SetCookie(name, value, domain, path, expires, maxAge, secure, httpOnly, sameSite, partitioned))
    }

    /// Construct a Set-Cookie header, rejecting values that cannot be safely written.
    pub fn toHeader(): Result<Header, HttpError> {
        if !checkedCookie(name, value) { return Err(headerMalformed("Set-Cookie", "invalid cookie name or value")) }
        val output = StringBuilder()
        output.append("${name}=${value}")
        if let Some(host) = domain {
            val normalized = match cookieDomain(host) {
                Some(valid) => valid,
                None => { return Err(headerMalformed("Set-Cookie", "invalid Domain attribute")) },
            }
            output.append("; Domain=${normalized}")
        }
        if let Some(target) = path {
            if !target.startsWith("/") || !cookieAttribute(target) { return Err(headerMalformed("Set-Cookie", "invalid Path attribute")) }
            output.append("; Path=${target}")
        }
        if let Some(time) = expires { output.append("; Expires=" + formatHttpDate(time)) }
        if let Some(age) = maxAgeSeconds { output.append("; Max-Age=${age}") }
        if secure { output.append("; Secure") }
        if httpOnly { output.append("; HttpOnly") }
        if partitioned { output.append("; Partitioned") }
        match sameSite {
            Strict => { output.append("; SameSite=Strict") },
            Lax => { output.append("; SameSite=Lax") },
            Unrestricted => { output.append("; SameSite=None") },
            Default => {},
        }
        Ok(Header.text("Set-Cookie", output.toString()))
    }
}

struct CookieOrigin(val host: String, val path: String, val secure: Bool, val ip: Bool)

fn cookieOrigin(url: Url): CookieOrigin? {
    val scheme = url.scheme() ?? ""
    val secure = lyraHttpHeaderNameEqual(scheme, "https")
    if !secure && !lyraHttpHeaderNameEqual(scheme, "http") { return None }
    val rawHost = url.host() ?? ""
    val address = IpAddress.parse(rawHost)
    val path = if url.path().startsWith("/") { url.path() } else { "/" }
    if let Ok(ip) = address { return Some(CookieOrigin(ip.toString(), path, secure, true)) }
    match domainToAscii(rawHost) {
        Ok(host) => Some(CookieOrigin(host, path, secure, false)),
        Err(_) => None,
    }
}

fn domainMatches(host: String, domain: String): Bool { host == domain || host.endsWith("." + domain) }

fn pathMatches(path: String, saved: String): Bool {
    path == saved || (path.startsWith(saved) && (saved.endsWith("/") || path[saved.size] == '/'))
}

fn defaultCookiePath(path: String): String {
    val bytes = path.toBytes()
    val slash = bytes.lastIndexOf(b"/") ?? 0
    if slash == 0 { "/" } else { headerSlice(bytes, 0, slash).toString().unwrap() }
}

fn cookieExpires(cookie: SetCookie, now: Instant): Int? {
    if let Some(age) = cookie.maxAgeSeconds {
        if age <= 0 { return Some(now.unixSeconds) }
        return Some(if now.unixSeconds > maximumRangeNumber - age { maximumRangeNumber } else { now.unixSeconds + age })
    }
    cookie.expires.map { it.unixSeconds }
}

struct StoredCookie(val cookie: SetCookie, val domain: String, val hostOnly: Bool, val path: String, val expires: Int?) {
    fn expired(now: Instant): Bool {
        if let Some(time) = expires { time <= now.unixSeconds } else { false }
    }
}

/// Thread-safe in-memory HTTP cookie storage. Feed it each response and ask it for the next request's Cookie header.
pub class CookieJar {
    val mutex: Mutex = Mutex()
    val cookies: List<StoredCookie> = []
    val capacity: Int
    val allowDomain: (String) -> Bool

    /// Create a jar with capacity for `capacity` cookies. By default all cookies are host-only.
    /// To enable cross-subdomain cookies, supply a policy that accepts only domains below public suffixes.
    pub init(capacity: Int = 3000, allowDomain: (String) -> Bool = (domain: String): Bool => { false }) {
        if capacity < 1 { throw BoundsError("cookie jar capacity must be positive") }
        this.capacity = capacity
        this.allowDomain = allowDomain
    }

    fn removeExpired(now: Instant): Unit {
        var index = cookies.size
        while index > 0 {
            index -= 1
            if cookies[index].expired(now) { val _ = cookies.removeAt(index) }
        }
    }

    fn insert(origin: CookieOrigin, cookie: SetCookie, now: Instant): Bool {
        val name = lowerAsciiName(cookie.name.toBytes())
        if cookie.partitioned || (cookie.secure && !origin.secure) || (cookie.sameSite == CookieSameSite.Unrestricted && !cookie.secure) { return false }
        if name.startsWith("__secure-") && !cookie.secure { return false }
        if name.startsWith("__host-") && (!cookie.secure || cookie.domain != None || cookie.path != Some("/")) { return false }

        var domain = origin.host
        var hostOnly = true
        if let Some(target) = cookie.domain {
            if origin.ip && target != origin.host || !domainMatches(origin.host, target) { return false }
            if !origin.ip && allowDomain(target) { domain = target; hostOnly = false }
            else if target != origin.host { return false }
        }
        val path = cookie.path ?? defaultCookiePath(origin.path)
        val stored = StoredCookie(cookie, domain, hostOnly, path, cookieExpires(cookie, now))

        withLock(mutex) {
            removeExpired(now)
            var replace: Int? = None
            for index in 0..<cookies.size {
                val previous = cookies[index]
                if previous.cookie.name != cookie.name { continue }
                if !origin.secure && previous.cookie.secure && (domainMatches(domain, previous.domain) || domainMatches(previous.domain, domain)) &&
                    pathMatches(path, previous.path) { return false }
                if previous.domain == domain && previous.path == path && previous.hostOnly == hostOnly { replace = Some(index) }
            }
            if let Some(index) = replace {
                if stored.expired(now) { val _ = cookies.removeAt(index) }
                else { cookies[index] = stored }
            } else if !stored.expired(now) {
                if cookies.size == capacity { val _ = cookies.removeAt(0) }
                cookies.add(stored)
            }
            true
        }
    }

    /// Store the response's separate Set-Cookie fields. Return how many fields passed validation and storage policy.
    pub fn store(url: Url, headers: FrozenList<Header>, now: Instant = Clock.now().instant()): Int {
        val origin = match cookieOrigin(url) { Some(value) => value, None => { return 0 } }
        var accepted = 0
        for header in headers {
            if !header.matches("Set-Cookie") || header.value.size > 4096 { continue }
            if let Ok(cookie) = SetCookie.parse(header.value, now) {
                if insert(origin, cookie, now) { accepted += 1 }
            }
        }
        accepted
    }

    /// Select and order unexpired cookies for an HTTP request. Pass the actual site context for browser navigation.
    pub fn header(url: Url, context: CookieSiteContext = CookieSiteContext.SameSite,
        now: Instant = Clock.now().instant()): Header? {
        val origin = match cookieOrigin(url) { Some(value) => value, None => { return None } }
        val matches = withLock(mutex) {
            removeExpired(now)
            val selected: List<StoredCookie> = []
            for item in cookies {
                if item.cookie.secure && !origin.secure { continue }
                if origin.host != item.domain && (item.hostOnly || origin.ip || !domainMatches(origin.host, item.domain)) { continue }
                if !pathMatches(origin.path, item.path) { continue }
                if context != CookieSiteContext.SameSite && item.cookie.sameSite != CookieSameSite.Unrestricted {
                    if context != CookieSiteContext.CrossSiteSafeNavigation || item.cookie.sameSite == CookieSameSite.Strict { continue }
                }
                selected.add(item)
            }
            selected
        }
        if matches.size == 0 { return None }
        val sorted = sortedBy(matches, (item: StoredCookie): Int => { -item.path.byteSize })
        val output = StringBuilder()
        for index in 0..<sorted.size {
            if index != 0 { output.append("; ") }
            val cookie = sorted[index].cookie
            output.append("${cookie.name}=${cookie.value}")
        }
        Some(Header.text("Cookie", output.toString()))
    }
}
