import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import unittest

from platform_cli import executable, running
from tls_fixture import OPENSSL, tls_fixture, trust_local


COMPILER = Path(sys.argv.pop(1)).resolve()


class WebSocketCodec(unittest.TestCase):
    def test_handshake_vectors_frames_limits_and_cancel(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/websocket-codec","version":"0.1.0"}', encoding='utf-8')
            (root / 'src/main.ly').write_text(r'''
import std.encoding.{decodeBase64}
import std.io.{ByteBuffer, ByteView, GrowingBuffer, MemoryReader, MutableByteView, ReadResult, TransferFailure}
import std.net.{NetError, Transport}
import std.websocket.{WebSocket, WebSocketErrorKind, WebSocketFrame, WebSocketOpcode, WebSocketRole,
    webSocketAcceptValue, webSocketClientKey}

class MemoryWire(val input: MemoryReader, val chunk: Int = 8192) {
    val output: GrowingBuffer = GrowingBuffer(262144)
    var eofDelivered: Bool = false

    async fn readInto(destination: MutableByteView): ReadResult {
        if eofDelivered { throw Exception("read after transport EOF") }
        val result = input.readInto(destination.slice(0, if destination.size < chunk { destination.size } else { chunk }))
        if let End(_) = result { eofDelivered = true }
        result
    }
    async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        output.writeSome(source.slice(0, if source.size < chunk { source.size } else { chunk }))
    }
    async fn shutdownWrite(): Result<Unit, NetError> { Ok({}) }
    async fn close(): Unit {}
    fn negotiatedProtocol(): Bytes? { None }
}

class PartialHeader(val ready: Channel<Unit>) {
    var started: Bool = false

    async fn readInto(destination: MutableByteView): ReadResult {
        if !started {
            started = true
            destination.set(0, 0x81).unwrap()
            return ReadResult.Data(1)
        }
        await ready.send({})
        await sleepMs(30000)
        ReadResult.End(0)
    }
    async fn writeSome(source: ByteView): Result<Int, TransferFailure> { Ok(source.size) }
    async fn shutdownWrite(): Result<Unit, NetError> { Ok({}) }
    async fn close(): Unit {}
    fn negotiatedProtocol(): Bytes? { None }
}

async fn reject(bytes: Bytes, kind: WebSocketErrorKind, role: WebSocketRole = WebSocketRole.Client, cap: Int = 16777216): Unit {
    val wire = MemoryWire(MemoryReader(bytes), 1)
    val socket = WebSocket(wire as dyn Transport, role, cap)
    match await socket.readFrame() {
        Err(error) => { #assert(error.kind == kind, error.message()) },
        Ok(_) => { throw Exception("invalid frame was accepted") },
    };
    #assert(match await socket.readFrame() { Err(error) => error.kind == WebSocketErrorKind.Closed, _ => false })
}

async fn roundTrip(size: Int, role: WebSocketRole, prefix: Bytes): Unit {
    val data = ByteBuffer(size)
    data.writable().fill(0x47).unwrap()
    val payload = data.view().snapshot().unwrap()
    val wire = MemoryWire(MemoryReader(b""))
    val sender = WebSocket(wire as dyn Transport, role)
    (await sender.writeFrame(WebSocketFrame(WebSocketOpcode.Binary, payload))).unwrap()
    val encoded = wire.output.snapshot()
    #assert(encoded.slice(0..<prefix.size) == prefix)
    #assert(encoded.size == prefix.size + size + (if role == WebSocketRole.Client { 4 } else { 0 }))
    val input = MemoryWire(MemoryReader(encoded))
    val recipientRole = if role == WebSocketRole.Client { WebSocketRole.Server } else { WebSocketRole.Client }
    val recipient = WebSocket(input as dyn Transport, recipientRole)
    val frame = (await recipient.readFrame()).unwrap().unwrap()
    #assert(frame.opcode == WebSocketOpcode.Binary && frame.final && frame.payload == payload)
    #assert((await recipient.readFrame()).unwrap() == None)
    #assert((await recipient.readFrame()).unwrap() == None)
}

async fn main(): Unit {
    #assert(webSocketAcceptValue("dGhlIHNhbXBsZSBub25jZQ==").unwrap() == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=")
    #assert(webSocketAcceptValue("dGhlIHNhbXBsZSBub25jZR==").isErr())
    #assert(webSocketAcceptValue("AQID").isErr())
    #assert(decodeBase64(webSocketClientKey().unwrap()).unwrap().size == 16)

    val sample = MemoryWire(MemoryReader(b"\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58"), 1)
    val server = WebSocket(sample as dyn Transport, WebSocketRole.Server)
    val greeting = (await server.readFrame()).unwrap().unwrap()
    #assert(greeting.opcode == WebSocketOpcode.Text && greeting.payload == b"Hello" && greeting.final)
    #assert((await server.readFrame()).unwrap() == None)
    #assert(match await server.writeFrame(WebSocketFrame(WebSocketOpcode.Ping, b"x", final: false)) {
        Err(error) => error.kind == WebSocketErrorKind.Protocol, _ => false,
    })
    (await server.writeFrame(WebSocketFrame(WebSocketOpcode.Pong, b"x"))).unwrap()
    #assert(sample.output.snapshot() == b"\x8a\x01x")

    await roundTrip(0, WebSocketRole.Client, b"\x82\x80")
    await roundTrip(125, WebSocketRole.Server, b"\x82\x7d")
    await roundTrip(126, WebSocketRole.Client, b"\x82\xfe\x00\x7e")
    await roundTrip(65535, WebSocketRole.Server, b"\x82\x7e\xff\xff")
    await roundTrip(65536, WebSocketRole.Client, b"\x82\xff\x00\x00\x00\x00\x00\x01\x00\x00")

    await reject(b"\x81\x00", WebSocketErrorKind.Protocol, role: WebSocketRole.Server)
    await reject(b"\x81\x80\x00\x00\x00\x00", WebSocketErrorKind.Protocol)
    await reject(b"\xc1\x00", WebSocketErrorKind.Protocol)
    await reject(b"\x83\x00", WebSocketErrorKind.Protocol)
    await reject(b"\x82\x7e\x00\x7d", WebSocketErrorKind.Protocol)
    await reject(b"\x82\x7f\x00\x00\x00\x00\x00\x00\xff\xff", WebSocketErrorKind.Protocol)
    await reject(b"\x82\x7f\x80\x00\x00\x00\x00\x00\x00\x00", WebSocketErrorKind.Protocol)
    await reject(b"\x09\x00", WebSocketErrorKind.Protocol)
    await reject(b"\x89\x7e", WebSocketErrorKind.Protocol)
    await reject(b"\x88\x01x", WebSocketErrorKind.Protocol)
    await reject(b"\x88\x02\x03\xed", WebSocketErrorKind.Protocol)
    await reject(b"\x88\x03\x03\xe8\xff", WebSocketErrorKind.InvalidUtf8)
    await reject(b"\x81\x02\xc3\x28", WebSocketErrorKind.InvalidUtf8)
    await reject(b"\x82\x05", WebSocketErrorKind.TooLarge, cap: 4)
    await reject(b"\x81", WebSocketErrorKind.Truncated)
    await reject(b"\x81\x7e\x00", WebSocketErrorKind.Truncated)
    await reject(b"\x81\x83\x01\x02\x03", WebSocketErrorKind.Truncated, role: WebSocketRole.Server)
    await reject(b"\x81\x02a", WebSocketErrorKind.Truncated)

    val ready = Channel<Unit>(0)
    val stream = PartialHeader(ready)
    val paused = WebSocket(stream as dyn Transport, WebSocketRole.Client)
    val pending = spawn paused.readFrame()
    val _ = await ready.receive()
    #assert(match await paused.readFrame() { Err(error) => error.kind == WebSocketErrorKind.Busy, _ => false })
    pending.cancel()
    #assert(match awaitOutcome(pending) { Cancelled(_) => true, _ => false })
    #assert(match await paused.readFrame() { Err(error) => error.kind == WebSocketErrorKind.Closed, _ => false })

    (await server.writeFrame(WebSocketFrame(WebSocketOpcode.Close, b"\x03\xe8"))).unwrap()
    #assert(match await server.writeFrame(WebSocketFrame(WebSocketOpcode.Binary, b"extra")) {
        Err(error) => error.kind == WebSocketErrorKind.Closed, _ => false,
    })
    #assert(sample.output.snapshot() == b"\x8a\x01x\x88\x02\x03\xe8")
}
''', encoding='utf-8')
            app = executable(root / 'program')
            build = subprocess.run([COMPILER, 'build', root, '-o', app], capture_output=True, timeout=45)
            self.assertEqual(build.returncode, 0, build.stderr.decode())
            run = subprocess.run([app], capture_output=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stderr.decode())


def masked_frame(opcode, payload):
    size = len(payload)
    if size <= 125:
        header = bytes([0x80 | opcode, 0x80 | size])
    else:
        header = bytes([0x80 | opcode, 0xFE]) + struct.pack('!H', size)
    key = os.urandom(4)
    return header + key + bytes(value ^ key[offset % 4] for offset, value in enumerate(payload))


@unittest.skipUnless(OPENSSL, 'OpenSSL is needed to generate an isolated local CA')
class WebSocketTls(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='lyra-wss-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / 'src').mkdir()
        (self.root / 'lyra.json').write_text('{"name":"test/websocket-tls","version":"0.1.0"}', encoding='utf-8')
        self.ca, self.chain, self.key = tls_fixture(self.root / 'certificates')
        self.trust = trust_local(self.ca)
        self.trust.set_alpn_protocols(['http/1.1'])

    def build(self, source, *options):
        (self.root / 'src/main.ly').write_text(source, encoding='utf-8')
        app = executable(self.root / ('release' if options else 'debug'))
        result = subprocess.run([COMPILER, 'build', self.root, *options, '-o', app], capture_output=True, timeout=45)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        return app

    def switch(self, connection, stream):
        self.assertEqual(connection.selected_alpn_protocol(), 'http/1.1')
        connection.sendall(b'GET /socket HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\n'
                           b'Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n'
                           b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n')
        self.assertEqual(stream.readline(), b'HTTP/1.1 101 Switching Protocols\r\n')
        fields = {}
        while (line := stream.readline()) != b'\r\n':
            self.assertTrue(line, 'TLS closed before the upgrading response was complete')
            name, value = line.split(b':', 1)
            fields[name.lower()] = value.strip()
        self.assertEqual(fields, {
            b'connection': b'Upgrade', b'upgrade': b'websocket',
            b'sec-websocket-accept': b's3pPLMBiTxaQ9kYGzzhZRbK+xOo=',
        })

    def read_frame(self, stream):
        prefix = stream.read(2)
        self.assertEqual(len(prefix), 2, 'TLS closed before the WebSocket frame header')
        flags, size = prefix
        self.assertTrue(flags & 0x80)
        self.assertEqual(flags & 0x70, 0)
        self.assertEqual(size & 0x80, 0)
        if size == 126:
            size, = struct.unpack('!H', stream.read(2))
        elif size == 127:
            size, = struct.unpack('!Q', stream.read(8))
        self.assertLessEqual(size, 16777216)
        payload = stream.read(size)
        self.assertEqual(len(payload), size)
        return flags & 0x0F, payload

    def test_native_tls_websocket_duplex_close_and_eof(self):
        source = r'''
import std.http.{HttpServerOptions, Request, Response, Router, listenTls}
import std.io.{readBytes}
import std.os.{args}
import std.websocket.{WebSocket, WebSocketFrame, WebSocketOpcode, acceptWebSocket}

async fn converse(socket: WebSocket): Unit {
    val request = (await socket.readFrame()).unwrap().unwrap()
    #assert(request.opcode == WebSocketOpcode.Binary && request.payload.size == 4096)
    val sending = spawn socket.writeFrame(WebSocketFrame(WebSocketOpcode.Binary, b"server:" + request.payload))
    val text = (await socket.readFrame()).unwrap().unwrap()
    #assert(text.opcode == WebSocketOpcode.Text && text.payload == "回应 🪶".toBytes())
    (await sending).unwrap()
    (await socket.writeFrame(WebSocketFrame(WebSocketOpcode.Text, text.payload))).unwrap()

    val ending = (await socket.readFrame()).unwrap().unwrap()
    #assert(ending.opcode == WebSocketOpcode.Close && ending.payload == b"\x03\xe8done")
    (await socket.writeFrame(ending)).unwrap()
}

async fn main(): Result<Unit, Error> {
    val paths = args()?
    val tls = listenTls(0, readBytes(paths[0])?, readBytes(paths[1])?, options: HttpServerOptions(capacity: 1))?
    val router = Router()
    router.get("/socket", async (request: Request): Response => {
        match acceptWebSocket(request, converse) {
            Ok(response) => response,
            Err(error) => Response.text(400, error.message()),
        }
    })
    router.get("/ready", async (_: Request): Response => { Response.text(200, "ready") })
    print(tls.port())
    await router.serve(tls)
    Ok({})
}
'''
        payload = bytes(range(256)) * 16
        message = '回应 🪶'.encode()
        for profile, options in (('debug', ()), ('release', ('--release',))):
            with self.subTest(profile=profile):
                app = self.build(source, *options)
                with running([app, self.chain, self.key]) as (_, output):
                    port = int(output.line())
                    with self.trust.wrap_socket(socket.create_connection(('127.0.0.1', port), timeout=6),
                                                server_hostname='localhost') as connection, connection.makefile('rb') as stream:
                        self.switch(connection, stream)
                        connection.sendall(masked_frame(2, payload) + masked_frame(1, message))
                        self.assertEqual(self.read_frame(stream), (2, b'server:' + payload))
                        self.assertEqual(self.read_frame(stream), (1, message))
                        close = struct.pack('!H', 1000) + b'done'
                        connection.sendall(masked_frame(8, close))
                        self.assertEqual(self.read_frame(stream), (8, close))
                        self.assertEqual(stream.read(1), b'')

                    with self.trust.wrap_socket(socket.create_connection(('127.0.0.1', port), timeout=6),
                                                server_hostname='localhost') as healthy, healthy.makefile('rb') as stream:
                        healthy.sendall(b'GET /ready HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n')
                        self.assertTrue(stream.read().endswith(b'\r\n\r\nready'))

    def test_graceful_shutdown_closes_scoped_websockets(self):
        source = r'''
import std.http.{HttpServerOptions, Request, Response, Router, Shutdown, listenTls}
import std.io.{ByteBuffer, readBytes, readLine}
import std.os.{args}
import std.sync.{AtomicInt}
import std.websocket.{WebSocket, WebSocketErrorKind, WebSocketFrame, WebSocketOpcode, acceptWebSocket}

async fn waitForControl(stop: Shutdown): Unit {
    val signal = await blocking { readLine() }
    #assert(signal.unwrap() == Some("drain"))
    stop.request()
}

async fn waitForDrain(request: Request, socket: WebSocket, mode: String): Unit {
    val never = Channel<Unit>(0)
    defer { print(if Task.cancelled() { "application cancelled" } else { "application returned" }) }
    if mode == "idle" {
        print("idle")
        val _ = await socket.readFrame()
        return
    }
    if mode == "closed" {
        (await socket.writeFrame(WebSocketFrame(WebSocketOpcode.Close, b"\x03\xe8finished"))).unwrap()
        print("closed")
        val _ = await never.receive()
        return
    }

    val storage = ByteBuffer(if mode == "stalled" { 12 * 1024 * 1024 } else { 4 * 1024 * 1024 })
    storage.writable().fill(0x51).unwrap()
    val complete = AtomicInt()
    val write = spawn (async () => {
        val result = await socket.writeFrame(WebSocketFrame(WebSocketOpcode.Binary, storage.view().snapshot().unwrap()))
        complete.store(1)
        result
    })()
    #assert(await request.waitShutdown())
    #assert(complete.load() == 0, "the frame must still be in flight when shutdown starts")
    val probe = WebSocketFrame(WebSocketOpcode.Ping, b"x")
    while true {
        match await socket.writeFrame(probe) {
            Err(error) => {
                if error.kind == WebSocketErrorKind.Closed { break }
                #assert(error.kind == WebSocketErrorKind.Busy, error.message())
            },
            Ok(_) => { throw Exception("another write went past an active frame") },
        };
        await sleepMs(1)
    }
    print("write sealed")
    if mode == "stalled" {
        val _ = await never.receive()
        return
    }
    (await write).unwrap()
}

async fn main(): Result<Unit, Error> {
    val paths = args()?
    val mode = paths[2]
    val stop = Shutdown()
    val grace = if mode == "stalled" { 2000 } else { 8000 }
    val tls = listenTls(0, readBytes(paths[0])?, readBytes(paths[1])?,
        options: HttpServerOptions(capacity: 1, graceMs: grace))?
    val router = Router()
    router.get("/socket", async (request: Request): Response => {
        match acceptWebSocket(request, (socket: WebSocket) => { waitForDrain(request, socket, mode) }) {
            Ok(response) => response,
            Err(error) => Response.text(400, error.message()),
        }
    })
    print(tls.port())
    val control = spawn waitForControl(stop)
    await router.serve(tls, Some(stop))
    await control
    Ok({})
}
'''
        idle_close = struct.pack('!H', 1001)
        app = self.build(source)
        for mode in ('idle', 'writing', 'closed', 'stalled'):
            with self.subTest(mode=mode), running([app, self.chain, self.key, mode]) as (process, output):
                size = (12 if mode == 'stalled' else 4) * 1024 * 1024
                port = int(output.line())
                with socket.socket() as raw:
                    raw.settimeout(8)
                    raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
                    raw.connect(('127.0.0.1', port))
                    with self.trust.wrap_socket(raw, server_hostname='localhost') as connection, connection.makefile('rb') as stream:
                        self.switch(connection, stream)
                        if mode in ('writing', 'stalled'):
                            self.assertEqual(stream.read(10), b'\x82\x7f' + struct.pack('!Q', size))
                        else:
                            self.assertEqual(output.line(), (mode + '\n').encode())
                            if mode == 'closed':
                                self.assertEqual(self.read_frame(stream), (8, struct.pack('!H', 1000) + b'finished'))
                        process.stdin.write(b'drain\n')
                        process.stdin.flush()
                        if mode in ('writing', 'stalled'):
                            self.assertEqual(output.line(timeout=5), b'write sealed\n')
                        if mode == 'writing':
                            self.assertEqual(stream.read(size).count(b'Q'), size)
                        if mode != 'stalled':
                            if mode != 'closed':
                                self.assertEqual(self.read_frame(stream), (8, idle_close))
                            self.assertEqual(stream.read(1), b'')
                        application_end = output.line(timeout=5)
                        if mode == 'writing':
                            self.assertIn(application_end, (b'application returned\n', b'application cancelled\n'))
                        else:
                            self.assertEqual(application_end, b'application cancelled\n')
                        self.assertEqual(process.wait(timeout=5), 0, process.stderr.read().decode())


if __name__ == '__main__':
    unittest.main()
