import std.io.{ByteView}
import std.text.{StringOps}

const maximumRangeNumber: Int = 9223372036854775807

fn unsignedDecimal(value: String): Int? {
    val bytes = value.toBytes()
    if bytes.size == 0 { return None }
    var result = 0
    for index in 0..<bytes.size {
        val digit: Int = bytes[index]
        if digit < 0x30 || digit > 0x39 { return None }
        val number = digit - 0x30
        result = if result > (maximumRangeNumber - number) / 10 { maximumRangeNumber } else { result * 10 + number }
    }
    Some(result)
}

fn decimalLess(left: String, right: String): Bool {
    val first = left.toBytes()
    val second = right.toBytes()
    var a = 0
    var b = 0
    while a < first.size && first[a] == 0x30 { a += 1 }
    while b < second.size && second[b] == 0x30 { b += 1 }
    val width = first.size - a
    if width != second.size - b { return width < second.size - b }
    for index in 0..<width {
        if first[a + index] != second[b + index] { return first[a + index] < second[b + index] }
    }
    false
}

/// A satisfiable half-open interval in one known-length HTTP representation.
pub struct ByteRange(
    /// Zero-based offset of the first included byte.
    pub val start: Int,
    /// Offset immediately after the last included byte.
    pub val end: Int,
) {
    /// Number of selected bytes.
    pub val count: Int get() { end - start }
    /// Select the range from a caller's byte view using its zero-based offsets.
    pub fn select(source: ByteView): ByteView { source.slice(start, end) }
    /// Form a Content-Range header for a 206 response with this one interval.
    pub fn contentRange(length: Int): Header { Header.text("Content-Range", "bytes ${start}-${end - 1}/${length}") }
}

/// Decision for a GET request's Range field after ordinary preconditions succeed.
pub enum ByteRangeSelection {
    /// Use the complete representation. No supported range applied.
    Full,
    /// Return HTTP 416 with the supplied Content-Range field.
    Unsatisfiable(Header),
    /// Return HTTP 206. Multiple intervals can be emitted using multipart/byteranges.
    Partial(FrozenList<ByteRange>),
}

fn ifRangeMatches(value: Bytes, validators: HttpValidators): Bool {
    if let Ok(candidate) = EntityTag.parse(value) {
        if let Some(current) = validators.tag { return candidate.matches(current) }
        return false
    }
    if !validators.modifiedStrong { return false }
    if let Some(modified) = validators.modified {
        if let Some(text) = value.toString() {
            if let Ok(candidate) = parseHttpDate(text) { return candidate.unixSeconds == modified.unixSeconds }
        }
    }
    false
}

fn resolveInterval(text: String, length: Int): Result<ByteRange?, HttpError> {
    val invalid = headerMalformed("Range", "invalid byte range interval")
    val parts = text.split("-")
    if parts.size != 2 || (parts[0] == "" && parts[1] == "") { return Err(invalid) }
    if parts[0] == "" {
        val suffix = match unsignedDecimal(parts[1]) { Some(value) => value, None => { return Err(invalid) } }
        if suffix == 0 || length == 0 { return Ok(None) }
        return Ok(Some(ByteRange(if suffix >= length { 0 } else { length - suffix }, length)))
    }
    val start = match unsignedDecimal(parts[0]) { Some(value) => value, None => { return Err(invalid) } }
    val last = if parts[1] == "" { maximumRangeNumber } else {
        val value = match unsignedDecimal(parts[1]) { Some(value) => value, None => { return Err(invalid) } }
        if value < start || (value == maximumRangeNumber && start == value && decimalLess(parts[1], parts[0])) { return Err(invalid) }
        value
    }
    if start >= length { return Ok(None) }
    Ok(Some(ByteRange(start, if last >= length - 1 { length } else { last + 1 })))
}

/// Resolve a `bytes` Range request against the selected representation's length.
/// Unsatisfiable intervals are dropped individually. At most `maxRanges` intervals are processed.
pub fn selectByteRanges(method: String, headers: FrozenList<Header>, length: Int,
    validators: HttpValidators = HttpValidators(), maxRanges: Int = 16): Result<ByteRangeSelection, HttpError> {
    if length < 0 || maxRanges < 1 { return Err(HttpError(HttpErrorKind.Invalid, "Range", "invalid representation length or range limit")) }
    if method != "GET" { return Ok(ByteRangeSelection.Full) }
    val fields = matchingHeaders(headers, "Range")
    if fields.size == 0 { return Ok(ByteRangeSelection.Full) }
    val condition = matchingHeaders(headers, "If-Range")
    if condition.size > 1 || (condition.size == 1 && !ifRangeMatches(condition[0], validators)) { return Ok(ByteRangeSelection.Full) }
    if fields.size != 1 { return Err(HttpError(HttpErrorKind.DuplicateHeader, "Range")) }

    val invalid = headerMalformed("Range", "invalid Range field value")
    val text = match trimHeader(fields[0]).toString() { Some(value) => value, None => { return Err(invalid) } }
    val separator = match text.indexOf("=") { Some(value) => value, None => { return Err(invalid) } }
    val unit = text.substring(0, separator)
    if !httpToken(unit.toBytes()) { return Err(invalid) }
    if !lyraHttpHeaderNameEqual(unit, "bytes") { return Ok(ByteRangeSelection.Full) }
    val resolved: List<ByteRange> = []
    var ranges = 0
    for raw in text.substring(separator + 1).split(",") {
        val interval = trimHeader(raw.toBytes()).toString().unwrap()
        if interval == "" { continue }
        ranges += 1
        if ranges > maxRanges { return Err(HttpError(HttpErrorKind.TooLarge, "Range", "too many byte range intervals")) }
        if let Some(range) = resolveInterval(interval, length)? { resolved.add(range) }
    }
    if ranges == 0 { return Err(invalid) }
    if resolved.size == 0 { return Ok(ByteRangeSelection.Unsatisfiable(Header.text("Content-Range", "bytes */${length}"))) }
    Ok(ByteRangeSelection.Partial(FrozenList(resolved)))
}
