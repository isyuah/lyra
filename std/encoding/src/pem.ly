import std.text.{StringOps}

/// One textual PEM block with its label and binary payload.
pub struct PemBlock(
    /// The nonempty ASCII label shared by the BEGIN and END lines. Spaces and hyphens can separate label components.
    pub val label: String,
    /// The raw binary payload represented by the Base64 body.
    pub val bytes: Bytes,
) {}

fn validPemLabel(label: String): Bool {
    val bytes = label.toBytes()
    var separated = true
    for index in 0..<bytes.size {
        val byte = bytes[index]
        if byte == 32 || byte == 45 {
            if separated { return false }
            separated = true
        } else {
            if byte < 33 || byte > 126 { return false }
            separated = false
        }
    }
    !separated
}

/// Write a PEM block with 64-character Base64 lines and matching boundaries.
pub fn encodePem(block: PemBlock): Result<String, DecodeError> {
    if !validPemLabel(block.label) { return Err(DecodeError("PEM label", None)) }
    val body = encodeBase64(block.bytes)
    var result = "-----BEGIN ${block.label}-----\n"
    var start = 0
    while start < body.size {
        val end = if start + 64 < body.size { start + 64 } else { body.size }
        result += body.substring(start, end) + "\n"
        start = end
    }
    Ok(result + "-----END ${block.label}-----\n")
}

fn removeCr(line: String): String {
    if line.endsWith("\r") { line.substring(0, line.size - 1) } else { line }
}

/// Decode one PEM block. LF and CRLF are accepted, and the boundary labels must match.
pub fn decodePem(text: String): Result<PemBlock, DecodeError> {
    val error = DecodeError("PEM block", None)
    val lines = text.split("\n")
    if lines.size < 2 { return Err(error) }
    val start = removeCr(lines[0])
    if start.size < 17 || !start.startsWith("-----BEGIN ") || !start.endsWith("-----") { return Err(error) }
    val label = start.substring(11, start.size - 5)
    if !validPemLabel(label) { return Err(error) }
    val boundary = "-----END ${label}-----"
    var body = ""
    var ended = false
    for index in 1..<lines.size {
        val line = removeCr(lines[index])
        if ended {
            if line != "" { return Err(error) }
        } else if line == boundary { ended = true }
        else { body += line }
    }
    if !ended { return Err(error) }
    Ok(PemBlock(label, decodeBase64(body)?))
}
