import std.collections.{stringSet}
import std.encoding.{decodeBase64, encodeBase64}
import std.hash.{legacySha1}
import std.http.{Request, Response}
import std.net.{Transport}
import std.rand.{secureBytes}
import std.url.{Url}

const acceptSuffix: Bytes = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

fn handshakeError(detail: String): WebSocketError { WebSocketError(WebSocketErrorKind.Handshake, detail) }

/// Generate a fresh client `Sec-WebSocket-Key` from 16 bytes of system randomness.
pub fn webSocketClientKey(): Result<String, WebSocketError> {
    match secureBytes(16) {
        Ok(bytes) => Ok(encodeBase64(bytes)),
        Err(error) => Err(WebSocketError(WebSocketErrorKind.Random, "cannot generate WebSocket client key", Some(error))),
    }
}

/// Compute the `Sec-WebSocket-Accept` expected for a canonical base64 client key.
pub fn webSocketAcceptValue(key: String): Result<String, WebSocketError> {
    if key.byteSize != 24 { return Err(handshakeError("Sec-WebSocket-Key must encode exactly 16 bytes")) }
    match decodeBase64(key) {
        Ok(bytes) => { if bytes.size != 16 { return Err(handshakeError("Sec-WebSocket-Key must encode exactly 16 bytes")) } },
        Err(_) => { return Err(handshakeError("Sec-WebSocket-Key must be canonical base64")) },
    };
    val hash = legacySha1()
    val digest = hash.update(key.toBytes() + acceptSuffix).flatMap { hash.digest() }
    match digest {
        Ok(bytes) => Ok(encodeBase64(bytes)),
        Err(error) => Err(WebSocketError(WebSocketErrorKind.Handshake, "cannot compute Sec-WebSocket-Accept", Some(error))),
    }
}

fn whitespace(byte: UInt8): Bool { byte == 0x20 || byte == 0x09 }

fn trimField(bytes: Bytes, start: Int, end: Int): Bytes {
    var first = start
    var last = end
    while first < last && whitespace(bytes[first]) { first += 1 }
    while last > first && whitespace(bytes[last - 1]) { last -= 1 }
    bytes.slice(first..<last)
}

fn singleField(request: Request, name: String): Result<Bytes, WebSocketError> {
    val fields = request.headerValues(name)
    if fields.size != 1 { return Err(handshakeError("expected exactly one ${name} header")) }
    val field = fields[0]
    val bytes = trimField(field, 0, field.size)
    if bytes.size == 0 { Err(handshakeError("${name} must not be empty")) } else { Ok(bytes) }
}

fn validateHost(request: Request): Result<Unit, WebSocketError> {
    val error = handshakeError("invalid Host header in WebSocket request")
    val name = (singleField(request, "Host")?).toString().toResult { error }?
    val parsed = Url.parse("ws://" + name).mapErr { error }?
    if parsed.authority() != Some(name) || parsed.host() == None || parsed.host() == Some("") || parsed.userInfo() != None {
        return Err(error)
    }
    Ok({})
}

fn protocolToken(bytes: Bytes): Bool {
    if bytes.size == 0 { return false }
    for byte in bytes {
        if (0x30 <= byte && byte <= 0x39) || (0x41 <= byte && byte <= 0x5A) || (0x61 <= byte && byte <= 0x7A) { continue }
        match byte {
            0x21 | 0x23 | 0x24 | 0x25 | 0x26 | 0x27 | 0x2A | 0x2B | 0x2D | 0x2E | 0x5E | 0x5F | 0x60 | 0x7C | 0x7E => {},
            _ => { return false },
        }
    }
    true
}

fn offeredProtocol(request: Request, selection: String?): Result<Unit, WebSocketError> {
    var offered = selection == None
    val selected = selection.map { it.toBytes() }
    val seen = stringSet()
    for field in request.headerValues("Sec-WebSocket-Protocol") {
        var start = 0
        for end in 0..field.size {
            if end != field.size && field[end] != 0x2C { continue }
            val token = trimField(field, start, end)
            if !protocolToken(token) { return Err(handshakeError("invalid Sec-WebSocket-Protocol offer")) }
            if !seen.add(token.toString().unwrap()) { return Err(handshakeError("duplicate Sec-WebSocket-Protocol offer")) }
            if selected == Some(token) { offered = true }
            start = end + 1
        }
    }
    if offered { Ok({}) } else { Err(handshakeError("the chosen WebSocket subprotocol was not offered")) }
}

async fn serveWebSocket(request: Request, socket: WebSocket, use: (WebSocket) -> Task<Unit>): Unit {
    taskGroup {
        val application = spawn use(socket)
        val drain = spawn (async (): Unit => {
            if await request.waitShutdown() {
                await socket.sendGoingAway()
                application.cancel()
            }
        })()
        val outcome = awaitOutcome(application)
        if !socket.draining() { drain.cancel() }
        if let Failed(error) = outcome { throw error }
    };
}

/// Validate a version 13 server handshake and prepare the HTTP/1.1 upgrading response.
/// The application chooses whether to accept the request's Origin and which offered subprotocol to select.
/// The callback owns one scoped connection and receives the frame codec in its server role.
/// A graceful listener shutdown attempts a Close with status 1001 before ending the callback.
pub fn acceptWebSocket(request: Request, use: (WebSocket) -> Task<Unit>, subprotocol: String? = None,
    maxFrameBytes: Int = defaultFrameBytes): Result<Response, WebSocketError> {
    if maxFrameBytes < 0 { return Err(WebSocketError(WebSocketErrorKind.Invalid, "WebSocket frame limit must be nonnegative")) }
    if request.method() != "GET" || !request.upgradeRequested("websocket") {
        return Err(handshakeError("expected an HTTP/1.1 GET requesting a WebSocket upgrade"))
    }
    validateHost(request)?
    if singleField(request, "Sec-WebSocket-Version")? != b"13" {
        return Err(WebSocketError(WebSocketErrorKind.UnsupportedVersion, "WebSocket version 13 is required"))
    }
    val key = (singleField(request, "Sec-WebSocket-Key")?).toString().toResult { handshakeError("invalid Sec-WebSocket-Key") }?
    val accept = webSocketAcceptValue(key)?
    offeredProtocol(request, subprotocol)?
    val response = Response.upgrade("websocket", (connection: dyn Transport) => {
        serveWebSocket(request, WebSocket(connection, WebSocketRole.Server, maxFrameBytes), use)
    }).withHeader("Sec-WebSocket-Accept", accept)
    Ok(if let Some(protocol) = subprotocol { response.withHeader("Sec-WebSocket-Protocol", protocol) } else { response })
}
