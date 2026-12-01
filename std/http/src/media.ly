import std.io.{ByteBuffer, ByteView}

fn headerSlice(value: Bytes, start: Int, end: Int): Bytes {
    ByteView.of(value).slice(start, end).snapshot().unwrap()
}

fn headerSpace(byte: UInt8): Bool { byte == 0x20 || byte == 0x09 }

fn trimHeader(value: Bytes): Bytes {
    var start = 0
    var end = value.size
    while start < end && headerSpace(value[start]) { start += 1 }
    while end > start && headerSpace(value[end - 1]) { end -= 1 }
    headerSlice(value, start, end)
}

fn tokenByte(byte: UInt8): Bool {
    (byte >= 0x30 && byte <= 0x39) || (byte >= 0x41 && byte <= 0x5A) || (byte >= 0x61 && byte <= 0x7A) ||
        match byte {
            0x21 => true, 0x23 => true, 0x24 => true, 0x25 => true, 0x26 => true, 0x27 => true, 0x2A => true,
            0x2B => true, 0x2D => true, 0x2E => true, 0x5E => true, 0x5F => true, 0x60 => true, 0x7C => true, 0x7E => true,
            _ => false,
        }
}

fn httpToken(value: Bytes): Bool {
    if value.size == 0 { return false }
    for index in 0..<value.size { if !tokenByte(value[index]) { return false } }
    true
}

fn lowerAsciiName(value: Bytes): String {
    val output = ByteBuffer(value.size)
    val destination = output.writable()
    for index in 0..<value.size {
        val byte = value[index]
        destination.set(index, if byte >= 0x41 && byte <= 0x5A { (byte + 32).toUInt8Checked().unwrap() } else { byte }).unwrap()
    }
    output.view().snapshot().unwrap().toString().unwrap()
}

fn headerMalformed(field: String, detail: String): HttpError { HttpError(HttpErrorKind.Malformed, field, detail) }

class FieldParser(val source: Bytes) {
    var offset: Int = 0

    fn end(): Bool { offset == source.size }

    fn skipSpace(): Unit {
        while !end() && headerSpace(source[offset]) { offset += 1 }
    }

    fn take(byte: UInt8): Bool {
        if end() || source[offset] != byte { return false }
        offset += 1
        true
    }

    fn token(): Bytes? {
        val start = offset
        while !end() && tokenByte(source[offset]) { offset += 1 }
        if start == offset { None } else { Some(headerSlice(source, start, offset)) }
    }

    fn value(): Bytes? {
        if !take(0x22) { return token() }
        // Locate the end first so the output allocation is bounded by this parameter.
        val start = offset
        var escapes = 0
        while !end() {
            if take(0x22) {
                val end = offset - 1
                if escapes == 0 { return Some(headerSlice(source, start, end)) }
                val result = ByteBuffer(end - start - escapes)
                val destination = result.writable()
                var index = start
                for slot in 0..<result.capacity {
                    if source[index] == 0x5C { index += 1 }
                    destination.set(slot, source[index]).unwrap()
                    index += 1
                }
                return Some(result.view().snapshot().unwrap())
            }
            if take(0x5C) { escapes += 1 }
            if end() || !quotedByte(source[offset]) { return None }
            offset += 1
        }
        None
    }
}

fn quotedByte(byte: UInt8): Bool { byte == 0x09 || (byte >= 0x20 && byte != 0x7F) }

fn mediaParameter(name: String, value: Bytes): Result<MediaParameter, HttpError> {
    if !httpToken(name.toBytes()) { return Err(headerMalformed("Content-Type", "invalid parameter name")) }
    for index in 0..<value.size {
        if !quotedByte(value[index]) { return Err(headerMalformed("Content-Type", "invalid parameter value")) }
    }
    Ok(MediaParameter(lowerAsciiName(name.toBytes()), value))
}

/// One media-type parameter. Its name is ASCII lowercase and its value preserves bytes after unquoting.
pub struct MediaParameter(
    /// Name in ASCII lowercase when obtained from a parsed media type.
    pub val name: String,
    /// Parameter bytes after unquoting and processing quoted-pair escapes.
    pub val value: Bytes,
)

/// An HTTP media type with ordered, case-insensitive parameter names.
pub class MediaType {
    /// ASCII lowercase top-level type, for example `text`.
    pub val type: String
    /// ASCII lowercase subtype, for example `plain`.
    pub val subtype: String
    /// Parameters in input order. Each name appears at most once.
    pub val parameters: FrozenList<MediaParameter>
    init(type: String, subtype: String, parameters: FrozenList<MediaParameter>) {
        this.type = type; this.subtype = subtype; this.parameters = parameters
    }

    /// Create a media type from two valid HTTP tokens.
    pub static fn create(type: String, subtype: String): Result<MediaType, HttpError> {
        if !httpToken(type.toBytes()) || !httpToken(subtype.toBytes()) {
            return Err(headerMalformed("Content-Type", "invalid media type or subtype"))
        }
        Ok(MediaType(lowerAsciiName(type.toBytes()), lowerAsciiName(subtype.toBytes()), FrozenList<MediaParameter>([])))
    }

    /// Parse a complete Content-Type header field value, including quoted values and escapes.
    pub static fn parse(value: Bytes): Result<MediaType, HttpError> {
        val invalid = headerMalformed("Content-Type", "invalid media type or parameter")
        val input = FieldParser(value)
        input.skipSpace()
        val type = match input.token() { Some(value) => value, None => { return Err(invalid) } }
        if !input.take(0x2F) { return Err(invalid) }
        val subtype = match input.token() { Some(value) => value, None => { return Err(invalid) } }
        val parameters: List<MediaParameter> = []
        input.skipSpace()
        while !input.end() {
            if !input.take(0x3B) { return Err(invalid) }
            input.skipSpace()
            val name = match input.token() { Some(value) => lowerAsciiName(value), None => { continue } }
            if !input.take(0x3D) { return Err(invalid) }
            val value = match input.value() { Some(value) => value, None => { return Err(invalid) } }
            for previous in parameters {
                if previous.name == name { return Err(headerMalformed("Content-Type", "duplicate media parameter: ${name}")) }
            }
            parameters.add(MediaParameter(name, value))
            input.skipSpace()
        }
        Ok(MediaType(lowerAsciiName(type), lowerAsciiName(subtype), FrozenList(parameters)))
    }

    /// Parse the UTF-8 spelling of a Content-Type field value.
    pub static fn parse(value: String): Result<MediaType, HttpError> { MediaType.parse(value.toBytes()) }

    /// Look up one parameter using ASCII case-insensitive comparison.
    pub fn parameter(name: String): Bytes? {
        for field in parameters { if lyraHttpHeaderNameEqual(field.name, name) { return Some(field.value) } }
        None
    }

    /// Return a copy with a valid parameter added or replaced in place.
    pub fn withParameter(name: String, value: Bytes): Result<MediaType, HttpError> {
        val parameter = mediaParameter(name, value)?
        val output: List<MediaParameter> = []
        var replaced = false
        for field in parameters {
            if field.name == parameter.name { output.add(parameter); replaced = true } else { output.add(field) }
        }
        if !replaced { output.add(parameter) }
        Ok(MediaType(type, subtype, FrozenList(output)))
    }

    /// Encode a Content-Type field value, quoting and escaping parameters where required.
    pub fn toBytes(): Bytes {
        val prefix = "${type}/${subtype}".toBytes()
        var size = prefix.size
        for field in parameters {
            size += 3 + field.name.byteSize + field.value.size
            if !httpToken(field.value) {
                size += 2
                for index in 0..<field.value.size {
                    if field.value[index] == 0x22 || field.value[index] == 0x5C { size += 1 }
                }
            }
        }
        val buffer = ByteBuffer(size)
        buffer.writable(0, prefix.size).copyFrom(ByteView.of(prefix)).unwrap()
        val output = buffer.writable()
        var offset = prefix.size
        for field in parameters {
            val name = "; ${field.name}=".toBytes()
            buffer.writable(offset, offset + name.size).copyFrom(ByteView.of(name)).unwrap()
            offset += name.size
            val quote = !httpToken(field.value)
            if quote { output.set(offset, 0x22).unwrap(); offset += 1 }
            for index in 0..<field.value.size {
                val byte = field.value[index]
                if quote && (byte == 0x22 || byte == 0x5C) { output.set(offset, 0x5C).unwrap(); offset += 1 }
                output.set(offset, byte).unwrap()
                offset += 1
            }
            if quote { output.set(offset, 0x22).unwrap(); offset += 1 }
        }
        buffer.view().snapshot().unwrap()
    }

    /// Create a typed Content-Type header for either direction of HTTP exchange.
    pub fn toHeader(): Header { Header("Content-Type", toBytes()) }
}

fn readMediaType(fields: List<Bytes>): Result<MediaType?, HttpError> {
    if fields.size == 0 { return Ok(None) }
    if fields.size != 1 { return Err(HttpError(HttpErrorKind.DuplicateHeader, "Content-Type")) }
    Ok(Some(MediaType.parse(fields[0])?))
}
