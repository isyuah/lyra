import std.encoding.{ByteOrder, readUInt, writeUInt}
import std.io.{ByteBuffer, ByteView, MutableByteView, ReadResult, writeAllAsync}
import std.net.{Transport}
import std.rand.{secureBytes}
import std.sync.{AtomicInt, Mutex, withLock}

const defaultFrameBytes: Int = 16777216
const maskChunkBytes: Int = 16384

/// WebSocket endpoints use opposite masking rules on the wire.
pub enum WebSocketRole {
    /// Require masked incoming frames and send unmasked frames.
    Server,
    /// Require unmasked incoming frames and send masked frames.
    Client,
}

/// RFC 6455 opcodes without extensions.
pub enum WebSocketOpcode {
    /// A fragment continuing the current message.
    Continuation,
    /// A UTF-8 message or its first fragment.
    Text,
    /// A binary message or its first fragment.
    Binary,
    /// Begin or acknowledge the closing handshake.
    Close,
    /// Request a Pong with the same payload.
    Ping,
    /// A Pong response or unsolicited heartbeat.
    Pong,
}

/// One WebSocket frame, with the mask already removed from `payload`.
pub struct WebSocketFrame(
    /// Frame opcode, including continuation and control opcodes.
    pub val opcode: WebSocketOpcode,
    /// Application bytes. Close payloads contain an optional network-order status code and a UTF-8 reason.
    pub val payload: Bytes,
    /// Whether the FIN bit is set. Control frames always set it.
    pub val final: Bool = true,
) {}

/// Failure categories for opening handshakes and frame transfers.
pub enum WebSocketErrorKind {
    /// The caller supplied an invalid setting.
    Invalid,
    /// The opening handshake was missing a required field or supplied an invalid value.
    Handshake,
    /// The peer requested a version other than 13.
    UnsupportedVersion,
    /// The frame violates a wire-format rule.
    Protocol,
    /// A complete text frame or a close reason contains invalid UTF-8.
    InvalidUtf8,
    /// The payload length exceeds the configured frame limit.
    TooLarge,
    /// The transport ended partway through a frame.
    Truncated,
    /// Another frame operation is active in this direction.
    Busy,
    /// The frame stream is closed in this direction.
    Closed,
    /// The underlying byte transport failed.
    Transport,
    /// The system random source could not generate a client key or masking key.
    Random,
}

/// A WebSocket failure, including the underlying error when available.
pub struct WebSocketError(
    /// Portable error category.
    pub val kind: WebSocketErrorKind,
    /// Description of the failed operation or invalid field.
    pub val detail: String,
    /// Original failure from a transport, digest, or random source.
    pub val cause: Error? = None,
) {
    /// Format the error with the underlying failure when one was supplied.
    pub fn message(): String {
        if let Some(error) = cause { detail + ": " + error.message } else { detail }
    }
}

const idle: Int = 0
const active: Int = 1
const ended: Int = 2
const failed: Int = 3

fn unavailable(state: Int, operation: String): WebSocketError {
    if state == failed { WebSocketError(WebSocketErrorKind.Closed, operation + " is closed") }
    else { WebSocketError(WebSocketErrorKind.Busy, operation + " is already active") }
}

enum WriteState { Idle, Writing, Closed, DrainPending, DrainReady(Bool) }

class FrameWrites {
    val mutex: Mutex = Mutex()
    val activeFinished: Channel<Unit> = Channel<Unit>(0)
    var state: WriteState = WriteState.Idle

    fn begin(): Result<Unit, WebSocketError> {
        withLock(mutex) {
            match state {
                Idle => { state = WriteState.Writing; Ok({}) },
                Writing => Err(WebSocketError(WebSocketErrorKind.Busy, "WebSocket write is already active")),
                Closed | DrainPending | DrainReady(_) => Err(WebSocketError(WebSocketErrorKind.Closed, "WebSocket write is closed")),
            }
        }
    }

    fn finish(reusable: Bool): Unit {
        withLock(mutex) {
            match state {
                Writing => { state = if reusable { WriteState.Idle } else { WriteState.Closed } },
                DrainPending => {
                    state = WriteState.DrainReady(reusable)
                    activeFinished.close()
                },
                _ => throw Exception("WebSocket writer reservation was lost"),
            };
        }
    }

    async fn claimDrain(): Bool {
        val wait = withLock(mutex) {
            match state {
                Idle => { state = WriteState.DrainReady(true); false },
                Writing => { state = WriteState.DrainPending; true },
                Closed => { state = WriteState.DrainReady(false); false },
                _ => throw Exception("WebSocket drain requested twice"),
            }
        }
        if wait { val _ = await activeFinished.receive() }
        withLock(mutex) {
            match state {
                DrainReady(reusable) => reusable,
                _ => throw Exception("WebSocket drain proceeded before the writer completed"),
            }
        }
    }

    fn draining(): Bool {
        withLock(mutex) { match state { DrainPending | DrainReady(_) => true, _ => false } }
    }
}

/// A WebSocket frame reader and writer over a caller-supplied transport.
/// One read and one write can run concurrently. The caller handles control replies and fragmented messages.
pub class WebSocket {
    val transport: dyn Transport
    val input: FrameInput
    val role: WebSocketRole
    val maxFrameBytes: Int
    val readState: AtomicInt = AtomicInt()
    val writes: FrameWrites = FrameWrites()

    /// Use a transport after completing the WebSocket handshake. `maxFrameBytes` bounds each payload in either direction.
    pub init(transport: dyn Transport, role: WebSocketRole, maxFrameBytes: Int = defaultFrameBytes) {
        if maxFrameBytes < 0 { throw BoundsError("WebSocket frame limit must be nonnegative") }
        this.transport = transport
        this.input = FrameInput(transport)
        this.role = role
        this.maxFrameBytes = maxFrameBytes
    }

    /// Read one frame. Transport EOF between frames returns `None`. A partial or malformed frame ends the read side.
    pub async fn readFrame(): Result<WebSocketFrame?, WebSocketError> {
        if !readState.compareExchange(idle, active) {
            val state = readState.load()
            if state == ended { return Ok(None) }
            return Err(unavailable(state, "WebSocket read"))
        }
        var next = failed
        defer { readState.store(next) }
        val result = (await decodeFrame(input, role == WebSocketRole.Server, maxFrameBytes))?
        next = if input.eof { ended } else { idle }
        Ok(result)
    }

    /// Write one frame, using a fresh secure mask in the client role. A sent Close or wire failure ends the write side.
    pub async fn writeFrame(frame: WebSocketFrame): Result<Unit, WebSocketError> {
        writes.begin()?
        var reusable = true
        defer { writes.finish(reusable) }
        if frame.payload.size > maxFrameBytes { return Err(frameTooLarge()) }
        validateShape(frame.opcode, frame.final, frame.payload.size)?
        validatePayload(frame.opcode, frame.final, frame.payload)?
        val encoded = encodeHeader(frame, role == WebSocketRole.Client)?
        reusable = false
        (await sendPart(transport, encoded.header))?
        (await sendPayload(transport, frame.payload, encoded.mask))?
        reusable = frame.opcode != WebSocketOpcode.Close
        Ok({})
    }

    async fn sendGoingAway(): Unit {
        if await writes.claimDrain() {
            // FIN, Close opcode, unmasked two-byte network-order status 1001.
            val _ = await sendPart(transport, ByteView.of(b"\x88\x02\x03\xe9"))
        }
    }

    fn draining(): Bool { writes.draining() }

    /// Close the byte transport. To send a WebSocket Close frame first, call `writeFrame` with opcode `Close`.
    pub async fn close(): Unit { await transport.close() }
}

fn frameTooLarge(): WebSocketError { WebSocketError(WebSocketErrorKind.TooLarge, "WebSocket frame exceeds its payload limit") }
fn protocolError(detail: String): WebSocketError { WebSocketError(WebSocketErrorKind.Protocol, detail) }

fn readOpcode(value: UInt8): Result<WebSocketOpcode, WebSocketError> {
    match value {
        0 => Ok(WebSocketOpcode.Continuation),
        1 => Ok(WebSocketOpcode.Text),
        2 => Ok(WebSocketOpcode.Binary),
        8 => Ok(WebSocketOpcode.Close),
        9 => Ok(WebSocketOpcode.Ping),
        10 => Ok(WebSocketOpcode.Pong),
        _ => Err(protocolError("reserved WebSocket opcode")),
    }
}

fn opcodeByte(opcode: WebSocketOpcode): UInt8 {
    match opcode { Continuation => 0, Text => 1, Binary => 2, Close => 8, Ping => 9, Pong => 10 }
}

fn validateShape(opcode: WebSocketOpcode, final: Bool, size: Int): Result<Unit, WebSocketError> {
    if opcodeByte(opcode) >= 8 && (!final || size > 125) {
        return Err(protocolError("WebSocket control frames must be final and have at most 125 payload bytes"))
    }
    if opcode == WebSocketOpcode.Close && size == 1 { return Err(protocolError("WebSocket Close needs a complete status code")) }
    Ok({})
}

fn validatePayload(opcode: WebSocketOpcode, final: Bool, payload: Bytes): Result<Unit, WebSocketError> {
    if opcode == WebSocketOpcode.Close && payload.size != 0 {
        val high: Int = payload[0]
        val code = high * 256 + payload[1]
        if !(1000 <= code && code <= 1003) && !(1007 <= code && code <= 1014) && !(3000 <= code && code <= 4999) {
            return Err(protocolError("invalid WebSocket Close status code ${code}"))
        }
        if payload.slice(2..<payload.size).toString() == None {
            return Err(WebSocketError(WebSocketErrorKind.InvalidUtf8, "invalid UTF-8 in WebSocket Close reason"))
        }
    }
    if opcode == WebSocketOpcode.Text && final && payload.toString() == None {
        return Err(WebSocketError(WebSocketErrorKind.InvalidUtf8, "invalid UTF-8 in WebSocket text frame"))
    }
    Ok({})
}

class FrameInput(val transport: dyn Transport) {
    var eof: Bool = false

    async fn read(destination: MutableByteView, allowEmptyEof: Bool = false): Result<Bool, WebSocketError> {
        var offset = 0
        while offset < destination.size && !eof {
            val result = await transport.readInto(destination.slice(offset, destination.size))
            val count = match result {
                Data(count) => count,
                End(count) => { eof = true; count },
                Failed(_, error) => { return Err(WebSocketError(WebSocketErrorKind.Transport, "WebSocket read failed", Some(error))) },
            }
            if count < 0 || count > destination.size - offset { throw Exception("Transport reported an invalid read count") }
            if count == 0 && !eof { throw Exception("Transport made no read progress") }
            offset += count
        }
        if offset == destination.size { return Ok(true) }
        if allowEmptyEof && offset == 0 { return Ok(false) }
        Err(WebSocketError(WebSocketErrorKind.Truncated, "transport ended inside a WebSocket frame"))
    }
}

async fn decodeFrame(input: FrameInput, masked: Bool, limit: Int): Result<WebSocketFrame?, WebSocketError> {
    val header = ByteBuffer(8)
    val present = (await input.read(header.writable(0, 2), allowEmptyEof: true))?
    if !present { return Ok(None) }
    val prefix = header.view(0, 2).snapshot().unwrap()
    val flags = prefix[0]
    val final = (flags & 0x80) != 0
    if (flags & 0x70) != 0 { return Err(protocolError("unexpected WebSocket RSV bits")) }
    val opcode = readOpcode(flags & 0x0F)?
    if ((prefix[1] & 0x80) != 0) != masked { return Err(protocolError("incorrect WebSocket masking for the endpoint role")) }
    val marker: Int = prefix[1] & 0x7F
    validateShape(opcode, final, marker)?
    val size = (await frameLength(input, header, marker))?
    if size > limit { return Err(frameTooLarge()) }

    val mask = if masked {
        val _ = (await input.read(header.writable(0, 4)))?
        Some(header.view(0, 4).snapshot().unwrap())
    } else { None }
    val content = ByteBuffer(size)
    val _ = (await input.read(content.writable()))?
    if let Some(key) = mask { unmaskPayload(content, key) }
    val payload = content.view().snapshot().unwrap()
    validatePayload(opcode, final, payload)?
    Ok(Some(WebSocketFrame(opcode, payload, final)))
}

async fn frameLength(input: FrameInput, buffer: ByteBuffer, marker: Int): Result<Int, WebSocketError> {
    if marker < 126 { return Ok(marker) }
    val width = if marker == 126 { 2 } else { 8 }
    val _ = (await input.read(buffer.writable(0, width)))?
    val length = readUInt(buffer.view(0, width), width, ByteOrder.BigEndian).unwrap()
    val minimum: UInt = if width == 2 { 126 } else { 65536 }
    if length < minimum { return Err(protocolError("noncanonical WebSocket payload length")) }
    length.toInt64Checked().toResult { protocolError("WebSocket payload length must fit in 63 bits") }
}

struct EncodedHeader(val header: ByteView, val mask: Bytes?)

fn encodeHeader(frame: WebSocketFrame, masked: Bool): Result<EncodedHeader, WebSocketError> {
    val size = frame.payload.size
    val width = if size <= 125 { 0 } else if size <= 65535 { 2 } else { 8 }
    val marker: UInt8 = if width == 0 { size.toUInt8Checked().unwrap() } else if width == 2 { 126 } else { 127 }
    val fin: UInt8 = if frame.final { 0x80 } else { 0 }
    val maskFlag: UInt8 = if masked { 0x80 } else { 0 }
    val header = ByteBuffer(2 + width + (if masked { 4 } else { 0 }))
    val bytes = header.writable()
    bytes.set(0, fin | opcodeByte(frame.opcode)).unwrap()
    bytes.set(1, maskFlag | marker).unwrap()
    if width != 0 {
        writeUInt(bytes.slice(2, 2 + width), size.toUInt64Checked().unwrap(), width, ByteOrder.BigEndian).unwrap()
    }
    val mask = if masked {
        val key = match secureBytes(4) {
            Ok(value) => value,
            Err(error) => { return Err(WebSocketError(WebSocketErrorKind.Random, "cannot generate WebSocket mask", Some(error))) },
        }
        bytes.slice(2 + width, header.capacity).copyFrom(ByteView.of(key)).unwrap()
        Some(key)
    } else { None }
    Ok(EncodedHeader(header.view(), mask))
}

fn maskBytes(destination: MutableByteView, input: Bytes, start: Int, key: Bytes, offset: Int): Unit {
    for index in 0..<destination.size {
        destination.set(index, input[start + index] ^ key[(offset + index) & 3]).unwrap()
    }
}

fn chunkLength(remaining: Int): Int { if remaining < maskChunkBytes { remaining } else { maskChunkBytes } }

fn unmaskPayload(content: ByteBuffer, key: Bytes): Unit {
    var offset = 0
    while offset < content.capacity {
        val end = offset + chunkLength(content.capacity - offset)
        val target = content.writable(offset, end)
        val input = target.view().snapshot().unwrap()
        maskBytes(target, input, 0, key, offset)
        offset = end
    }
}

async fn sendPart(transport: dyn Transport, bytes: ByteView): Result<Unit, WebSocketError> {
    match await writeAllAsync(transport, bytes) {
        Ok(_) => Ok({}),
        Err(error) => Err(WebSocketError(WebSocketErrorKind.Transport, "WebSocket write failed", Some(Error(error)))),
    }
}

async fn sendPayload(transport: dyn Transport, payload: Bytes, mask: Bytes?): Result<Unit, WebSocketError> {
    if let Some(key) = mask {
        val buffer = ByteBuffer(chunkLength(payload.size))
        var offset = 0
        while offset < payload.size {
            val chunk = buffer.writable(0, chunkLength(payload.size - offset))
            maskBytes(chunk, payload, offset, key, offset)
            (await sendPart(transport, chunk.view()))?
            offset += chunk.size
        }
        Ok({})
    } else { await sendPart(transport, ByteView.of(payload)) }
}
