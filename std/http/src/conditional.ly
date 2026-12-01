import std.io.{ByteBuffer, ByteView}
import std.text.{StringOps}
import std.time.{Clock, Date, Instant}

fn monthNames(): List<String> { ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"] }

fn monthNumber(value: String): Int? {
    val months = monthNames()
    for index in 0..<months.size { if months[index] == value { return Some(index + 1) } }
    None
}

fn shortWeekdays(): List<String> { ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"] }

fn dayName(value: String, long: Bool): Bool {
    val names = if long { ["Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"] } else { shortWeekdays() }
    for name in names { if value == name { return true } }
    false
}

fn numericField(text: String, size: Int): Bool {
    val bytes = text.toBytes()
    if bytes.size != size { return false }
    for index in 0..<bytes.size { if bytes[index] < 0x30 || bytes[index] > 0x39 { return false } }
    true
}

fn twoDigits(value: Int): String { if value < 10 { "0${value}" } else { value.toString() } }

fn fourDigits(value: Int): String { twoDigits(value / 100) + twoDigits(value % 100) }

fn readDateParts(day: String, month: String, year: String, clock: String): Instant? {
    if !numericField(day, 2) || !numericField(year, 4) || clock.byteSize != 8 { return None }
    val number = monthNumber(month)
    if let Some(value) = number {
        return match Instant.parse("${year}-${twoDigits(value)}-${day}T${clock}Z") {
            Ok(time) => Some(time),
            Err(_) => None,
        }
    }
    None
}

fn dateWithoutComma(parts: List<String>): Instant? {
    if !dayName(parts[0], false) { return None }
    if parts.size == 5 { return readDateParts(parts[2], parts[1], parts[4], parts[3]) }
    if parts.size == 6 && parts[2] == "" && numericField(parts[3], 1) {
        return readDateParts("0" + parts[3], parts[1], parts[5], parts[4])
    }
    None
}

/// Parse an HTTP-date, accepting IMF-fixdate and the two obsolete formats.
/// `reference` resolves the century in a date that carries a two-digit year.
pub fn parseHttpDate(value: String, reference: Instant = Clock.now().instant()): Result<Instant, HttpError> {
    val invalid = headerMalformed("HTTP-date", "invalid HTTP date")
    val text = trimHeader(value.toBytes()).toString().unwrap()
    val parts = text.split(" ")
    if !parts[0].endsWith(",") {
        return match dateWithoutComma(parts) { Some(time) => Ok(time), None => Err(invalid) }
    }
    val weekday = parts[0].substring(0, parts[0].size - 1)
    if parts.size == 6 && parts[5] == "GMT" && dayName(weekday, false) {
        return match readDateParts(parts[1], parts[2], parts[3], parts[4]) { Some(time) => Ok(time), None => Err(invalid) }
    }
    if parts.size != 4 || parts[3] != "GMT" || !dayName(weekday, true) { return Err(invalid) }
    val date = parts[1].split("-")
    if date.size != 3 || !numericField(date[2], 2) { return Err(invalid) }
    val current = reference.toString()
    val limitYear = current.substring(0, 4).parseInt().unwrap() + 50
    val suffix = date[2].parseInt().unwrap()
    var year = limitYear / 100 * 100 + suffix
    if year > limitYear || year > 9999 { year -= 100 }
    var parsed = readDateParts(date[0], date[1], fourDigits(year), parts[2])
    if let Some(time) = parsed {
        if year == limitYear && time.toString().substring(4, 19) > current.substring(4, 19) {
            parsed = readDateParts(date[0], date[1], fourDigits(year - 100), parts[2])
        }
    }
    match parsed { Some(time) => Ok(time), None => Err(invalid) }
}

/// Format an instant as an IMF-fixdate in UTC at whole-second precision.
pub fn formatHttpDate(instant: Instant): String {
    val iso = instant.toString()
    val date = Date.parse(iso.substring(0, 10)).unwrap()
    val days = date.daysSince(Date.parse("1970-01-01").unwrap())
    val weekday = (days % 7 + 11) % 7
    "${shortWeekdays()[weekday]}, ${twoDigits(date.day)} ${monthNames()[date.month - 1]} ${fourDigits(date.year)} ${iso.substring(11, 19)} GMT"
}

fn tagByte(byte: UInt8): Bool { byte == 0x21 || (byte >= 0x23 && byte != 0x7F) }

fn readTag(input: FieldParser): EntityTag? {
    val weak = input.take(0x57)
    if weak && !input.take(0x2F) { return None }
    if !input.take(0x22) { return None }
    val start = input.offset
    while !input.end() && tagByte(input.source[input.offset]) { input.offset += 1 }
    if !input.take(0x22) { return None }
    Some(EntityTag(headerSlice(input.source, start, input.offset - 1), weak))
}

/// Entity metadata for strong and weak HTTP comparisons. The opaque tag preserves raw field bytes.
pub class EntityTag {
    /// The original tag bytes inside the quotation marks.
    pub val opaque: Bytes
    /// Whether the tag only supports weak comparison and is written with a `W/` prefix.
    pub val weak: Bool
    init(opaque: Bytes, weak: Bool) { this.opaque = opaque; this.weak = weak }

    /// Validate an opaque value and assign its comparison strength.
    pub static fn create(opaque: Bytes, weak: Bool = false): Result<EntityTag, HttpError> {
        for index in 0..<opaque.size {
            if !tagByte(opaque[index]) { return Err(headerMalformed("ETag", "invalid opaque entity tag")) }
        }
        Ok(EntityTag(opaque, weak))
    }

    /// Parse a complete field value such as `W/"current"` or `"current"`.
    pub static fn parse(value: Bytes): Result<EntityTag, HttpError> {
        val input = FieldParser(value)
        input.skipSpace()
        if let Some(tag) = readTag(input) {
            input.skipSpace()
            if input.end() { return Ok(tag) }
        }
        Err(headerMalformed("ETag", "invalid entity tag"))
    }

    /// Compare two tags by opaque value; strong comparison additionally requires both to be strong.
    pub fn matches(other: EntityTag, strong: Bool = true): Bool { opaque == other.opaque && (!strong || (!weak && !other.weak)) }

    /// Encode the validated ETag field.
    pub fn toHeader(): Header {
        val prefix = if weak { b"W/\"" } else { b"\"" }
        val buffer = ByteBuffer(prefix.size + opaque.size + 1)
        buffer.writable(0, prefix.size).copyFrom(ByteView.of(prefix)).unwrap()
        buffer.writable(prefix.size, prefix.size + opaque.size).copyFrom(ByteView.of(opaque)).unwrap()
        buffer.writable().set(buffer.capacity - 1, 0x22).unwrap()
        Header("ETag", buffer.view().snapshot().unwrap())
    }
}

/// Current representation metadata used by request preconditions and byte ranges.
pub struct HttpValidators(
    /// Entity tag of the selected representation, when one is available.
    pub val tag: EntityTag? = None,
    /// Representation modification time, compared at whole-second precision.
    pub val modified: Instant? = None,
    /// Whether the modification time is strong enough to validate If-Range.
    pub val modifiedStrong: Bool = false,
)

/// Result of the RFC 9110 precondition evaluation order.
pub enum Preconditions {
    /// Continue handling the request or evaluate its byte range.
    Proceed,
    /// The unchanged representation can be served using HTTP 304.
    NotModified,
    /// The selected representation failed the requested condition; return HTTP 412.
    Failed,
}

fn matchesTags(fields: List<Bytes>, name: String, exists: Bool, tag: EntityTag?, strong: Bool): Result<Bool, HttpError> {
    val invalid = headerMalformed(name, "expected an entity tag list or *")
    if fields.size == 1 && trimHeader(fields[0]) == b"*" { return Ok(exists) }
    var matched = false
    var any = false
    for field in fields {
        val input = FieldParser(field)
        input.skipSpace()
        while !input.end() {
            if !input.take(0x2C) {
                val candidate = match readTag(input) { Some(value) => value, None => { return Err(invalid) } }
                any = true
                if let Some(current) = tag { if candidate.matches(current, strong) { matched = true } }
                input.skipSpace()
                if !input.end() && !input.take(0x2C) { return Err(invalid) }
            }
            input.skipSpace()
        }
    }
    if any { Ok(exists && matched) } else { Err(invalid) }
}

fn dateCondition(headers: FrozenList<Header>, name: String): Instant? {
    val fields = matchingHeaders(headers, name)
    if fields.size != 1 { return None }
    val text = match fields[0].toString() { Some(value) => value, None => { return None } }
    match parseHttpDate(text) { Ok(value) => Some(value), Err(_) => None }
}

/// Evaluate request preconditions against the representation that would otherwise be selected.
/// Malformed entity tag lists return a structured HTTP error. Invalid conditional dates are ignored.
pub fn evaluatePreconditions(method: String, headers: FrozenList<Header>, exists: Bool,
    validators: HttpValidators = HttpValidators()): Result<Preconditions, HttpError> {
    val ifMatch = matchingHeaders(headers, "If-Match")
    if ifMatch.size != 0 {
        if !matchesTags(ifMatch, "If-Match", exists, validators.tag, true)? { return Ok(Preconditions.Failed) }
    } else if let Some(modified) = validators.modified {
        if let Some(unmodified) = dateCondition(headers, "If-Unmodified-Since") {
            if exists && modified.unixSeconds > unmodified.unixSeconds { return Ok(Preconditions.Failed) }
        }
    }

    val cacheMethod = method == "GET" || method == "HEAD"
    val ifNoneMatch = matchingHeaders(headers, "If-None-Match")
    if ifNoneMatch.size != 0 {
        if matchesTags(ifNoneMatch, "If-None-Match", exists, validators.tag, false)? {
            return Ok(if cacheMethod { Preconditions.NotModified } else { Preconditions.Failed })
        }
    } else if cacheMethod && exists {
        if let Some(modified) = validators.modified {
            if let Some(since) = dateCondition(headers, "If-Modified-Since") {
                if modified.unixSeconds <= since.unixSeconds { return Ok(Preconditions.NotModified) }
            }
        }
    }
    Ok(Preconditions.Proceed)
}
