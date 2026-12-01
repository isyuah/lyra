import contextlib
import http.client
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import unittest

from platform_cli import WINDOWS, executable, running


COMPILER = Path(sys.argv.pop(1)).resolve()

SOURCE = '''
import std.http.{HttpServerOptions, Request, Response, ResponseWriter, Router, Shutdown, listen, serveTransport}
import std.net.{IpAddress, Listener, SocketAddress, listenTcp}
import std.os.{args}
import std.sync.{AtomicInt}
import std.text.{StringOps}
import std.websocket.{WebSocket, acceptWebSocket}

async fn serveSocket(request: Request, socket: WebSocket, active: AtomicInt): Unit {
    val _ = active.fetchAdd(1)
    defer {
        val _ = active.fetchAdd(-1)
        if request.target() == "/ws?probe" { print("ws-released") }
    }
    val _ = await socket.readFrame()
}

async fn main(): Unit {
    val arguments = args().unwrap()
    val maximum = arguments[1].parseInt().unwrap()
    val connections = if arguments.size == 3 { Some(arguments[2].parseInt().unwrap()) } else { None }
    val options = HttpServerOptions(capacity: 1, maxLongLived: maximum, maxConnections: connections, graceMs: 15000, writeTimeoutMs: 5000)
    val shutdown = Shutdown()
    val active = AtomicInt()
    val router = Router()
    router.get("/peer", async (request: Request): Response => {
        val address = request.peerAddress().unwrap()
        Response.text(200, address.toString())
    })
    router.get("/sse", async (request: Request): Response => {
        Response.stream(200, "text/event-stream", async (writer: ResponseWriter) => {
            val _ = active.fetchAdd(1)
            defer {
                val _ = active.fetchAdd(-1)
                if request.target() == "/sse?probe" { print("sse-released") }
            }
            (await writer.write(b"data: ready\\n\\n"))?
            if await writer.waitShutdown() { (await writer.write(b"data: bye\\n\\n"))? }
            Ok({})
        })
    })
    router.get("/ws", async (request: Request): Response => {
        acceptWebSocket(request, (socket: WebSocket) => { serveSocket(request, socket, active) }).unwrap()
    })
    router.get("/stop", async (request: Request): Response => {
        shutdown.request()
        Response.text(200, "draining")
    })
    if arguments[0] == "external" {
        val bound = SocketAddress(IpAddress.parse("127.0.0.1").unwrap(), 0)
        val incoming = (await listenTcp(bound)).unwrap()
        print(incoming.localAddress().port)
        (await serveTransport(incoming as dyn Listener, router.handler(), options, shutdown)).unwrap()
    } else {
        val listener = listen(0, options: options).unwrap()
        print(listener.port())
        await router.serve(listener, Some(shutdown))
    }
    #assert(active.load() == 0)
    print("stopped")
}
'''


class LongLivedHttp(unittest.TestCase):
    def raise_descriptor_limit(self, count):
        if WINDOWS:
            return
        import resource

        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        minimum = count + 80
        if hard != resource.RLIM_INFINITY and hard < minimum:
            self.skipTest(f'{minimum} descriptors required; hard limit is {hard}')
        if soft != resource.RLIM_INFINITY and soft < minimum:
            resource.setrlimit(resource.RLIMIT_NOFILE, (minimum, hard))
            self.addCleanup(resource.setrlimit, resource.RLIMIT_NOFILE, (soft, hard))

    def start(self, stack, port, path, method='GET', upgrade=False):
        client = stack.enter_context(socket.create_connection(('127.0.0.1', port), timeout=8))
        headers = '\r\nHost: localhost\r\n'
        if upgrade:
            headers += ('Connection: Upgrade\r\nUpgrade: websocket\r\n'
                        'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n')
        else:
            headers += 'Connection: close\r\n'
        client.sendall(f'{method} {path} HTTP/1.1{headers}\r\n'.encode('ascii'))
        response = stack.enter_context(contextlib.closing(http.client.HTTPResponse(client, method=method)))
        response.begin()
        return client, response

    def open_stream(self, stack, port, path):
        client, response = self.start(stack, port, path)
        self.assertEqual((response.status, response.getheader('Content-Type'), response.read(13)),
                         (200, 'text/event-stream', b'data: ready\n\n'))
        return client, response

    def open_websocket(self, stack, port, path):
        client, response = self.start(stack, port, path, upgrade=True)
        self.assertEqual(response.status, 101, response.reason)
        self.assertEqual(response.getheader('Sec-WebSocket-Accept'), 's3pPLMBiTxaQ9kYGzzhZRbK+xOo=')
        return client, response

    def reset(self, client, response):
        client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('HH' if WINDOWS else 'ii', 1, 0))
        response.close()
        client.close()

    def check_peer(self, port):
        with contextlib.ExitStack() as exchange:
            client, response = self.start(exchange, port, '/peer')
            host, client_port = client.getsockname()
            self.assertEqual((response.status, response.read()), (200, f'{host}:{client_port}'.encode()))

    def exercise(self, app, mode, pairs, max_connections=None):
        limits = [str(2 * pairs)] if max_connections is None else [str(max_connections), str(max_connections)]
        with running([app, mode, *limits], env={**os.environ, 'LYRA_HTTP_REACTORS': '2'}) as (process, output):
            port = int(output.line())
            with contextlib.ExitStack() as clients:
                events = [self.open_stream(clients, port, '/sse?probe')]
                websockets = [self.open_websocket(clients, port, '/ws?probe')]
                for index in range(1, pairs):
                    events.append(self.open_stream(clients, port, '/sse'))
                    websockets.append(self.open_websocket(clients, port, '/ws'))
                    if index % 256 == 0:
                        self.check_peer(port)
                for _ in range(8):
                    self.check_peer(port)
                with contextlib.ExitStack() as rejected:
                    for path in ('/sse', '/ws'):
                        _, response = self.start(rejected, port, path, upgrade=path == '/ws')
                        self.assertEqual((response.status, response.getheader('Retry-After')), (503, '1'))
                        self.assertEqual(response.read(), b'long-lived HTTP session limit reached')
                    _, head = self.start(rejected, port, '/sse', method='HEAD')
                    self.assertEqual((head.status, head.read()), (200, b''))

                self.reset(*events[0])
                self.assertEqual(output.line(), b'sse-released\n')
                events[0] = self.open_stream(clients, port, '/sse')
                self.reset(*websockets[0])
                self.assertEqual(output.line(), b'ws-released\n')
                websockets[0] = self.open_websocket(clients, port, '/ws')
                self.check_peer(port)

                with contextlib.ExitStack() as stopping:
                    _, response = self.start(stopping, port, '/stop')
                    self.assertEqual((response.status, response.read()), (200, b'draining'))
                for client, response in events:
                    self.assertEqual(response.read(), b'data: bye\n\n')
                for client, response in websockets:
                    with client.makefile('rb') as stream:
                        opcode, length = stream.read(2)
                        self.assertEqual(opcode, 0x88)
                        self.assertEqual(stream.read(length)[:2], struct.pack('!H', 1001))
                        self.assertEqual(stream.read(), b'')
                self.assertEqual(output.line(), b'stopped\n')
                self.assertEqual(process.wait(timeout=10), 0, process.stderr.read())

    def test_separate_capacity_and_peer_for_native_and_external_transports(self):
        with tempfile.TemporaryDirectory(prefix='lyra-http-capacity-') as temporary:
            root = Path(temporary)
            (root / 'src').mkdir()
            (root / 'src/main.ly').write_text(SOURCE, encoding='utf-8')
            (root / 'lyra.json').write_text('{"name":"test/http-long-lived","version":"1.0.0"}', encoding='utf-8')
            app = executable(root / 'server')
            built = subprocess.run([COMPILER, 'build', root, '-o', app], capture_output=True, timeout=60)
            self.assertEqual(built.returncode, 0, built.stderr.decode())
            with self.subTest(mode='external'):
                self.exercise(app, 'external', 8)
            with self.subTest(mode='physical-connection-limit'):
                self.exercise(app, 'native', 2, max_connections=6)
            with self.subTest(mode='native'):
                self.raise_descriptor_limit(2050)
                self.exercise(app, 'native', 1025)


if __name__ == '__main__':
    unittest.main()
