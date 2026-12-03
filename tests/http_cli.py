from concurrent.futures import ThreadPoolExecutor
import contextlib
import http.client
import json
import os
from pathlib import Path
import queue
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import unittest

from platform_cli import WINDOWS, executable, running
from tls_fixture import OPENSSL, tls_fixture, trust_local


COMPILER = Path(sys.argv.pop(1)).resolve()
CANCELLATION = Path(__file__).resolve().parent / "fixtures/http-cancel"

HTTP_HELPERS = '''
import std.http.{HttpError}
import std.http.{HttpErrorKind}
import std.http.{HttpServerOptions}
import std.http.{listen}
import std.http.{Response}

fn requireHttp<T>(result: Result<T, HttpError>): T {
    match result { Ok(value) => value, Err(error) => throw Exception(error.message()) }
}

fn failed<T>(result: Result<T, HttpError>, expected: HttpErrorKind): Bool {
    match result { Err(error) => error.kind == expected, Ok(_) => false }
}
'''


@contextlib.contextmanager
def server(app, *arguments):
    with running([app, *arguments], env={**os.environ, "UV_THREADPOOL_SIZE": "1"}) as (process, output):
        line = output.line()
        if not line:
            raise RuntimeError(f"server exited ({process.wait(timeout=5)}): {process.stderr.read().decode(errors='replace')}")
        yield int(line), process, output


def reset_on_close(connection):
    connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('HH' if WINDOWS else 'ii', 1, 0))


def exchange(port, method, target, body=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        conn.request(method, target, body=body)
        response = conn.getresponse()
        return response.status, response.getheader("Content-Type"), response.read()
    finally:
        conn.close()


class HTTP(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name) / "HTTP 服务"
        self.root.mkdir()

    def profiles(self, package, *package_flags):
        for profile, flags in (("debug", []), ("release", ["--release"])):
            output = executable(self.root / profile)
            built = subprocess.run([COMPILER, "build", package, *package_flags, "-o", output, *flags], capture_output=True, timeout=45)
            self.assertEqual(built.returncode, 0, built.stderr.decode())
            yield profile, output

    def test_native_async_extern_is_private_to_the_sdk(self):
        package = self.root / "native-extern"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http-native-extern","version":"1.0.0"}')
        source = package / "src/main.ly"
        for declaration in ("extern fn hostTask(): Task<Int>;", "extern fn lyraHttpListenerCloseAsync(handle: CPtr): Task<Unit>;"):
            with self.subTest(declaration=declaration):
                source.write_text(declaration + "\nfn main(): Unit {}\n", encoding="utf-8")
                result = subprocess.run([COMPILER, "check", package, "--diagnostics=json"], capture_output=True, timeout=20)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("LYF0001", [diagnostic["code"] for diagnostic in json.loads(result.stderr)])

    def test_json_response_uses_default_or_explicit_codecs(self):
        package = self.root / 'json-response'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/http-json-response","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(r'''
import std.http.{Response, ResponseBody}
import std.json.{JsonCodec, jsonCodec, jsonString}

#derive(Json, export jsonCodec)
struct User(pub val name: String)

fn compactUser(): JsonCodec<User> {
    jsonCodec<User>((user, _) => { Ok(jsonString(user.name)) }, (node, path) => { Ok(User(node.readString(path)?)) })
}

fn check(response: Response, code: Int, body: String): Unit {
    #assert(response.code == code && response.contentType == "application/json")
    #assert(match response.body { ResponseBody.Buffered(bytes) => bytes == body.toBytes(), _ => false })
}

fn main(): Unit {
    val user = User("Ada")
    check(Response.json(user), 200, r#"{"name":"Ada"}"#)
    check(Response.json(user, code: 201), 201, r#"{"name":"Ada"}"#)
    check(Response.json(user, codec: compactUser(), code: 202), 202, r#""Ada""#)
    check(Response.json([user]), 200, r#"[{"name":"Ada"}]"#)
    check(Response.json("中\n"), 200, r#""中\n""#)
    check(Response.json(42, 202), 202, "42")
    check(Response.json(true), 200, "true")
    check(Response.json([[1, 2], [3]]), 200, "[[1,2],[3]]")
}
''', encoding='utf-8')
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile):
                result = subprocess.run([app], capture_output=True, timeout=10)
                self.assertEqual((result.returncode, result.stdout, result.stderr), (0, b'', b''))

    def test_serve_runs_handlers_in_parallel_with_configured_limits(self):
        package = self.root / 'handler-parallelism'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/http-handler-parallelism","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
import std.http.{Request, Router, Shutdown}
import std.io.{readLine}
import std.os.{args}
import std.sync.{AtomicInt}
import std.text.{StringOps}

async fn main(): Unit {
    for value in [-1, 0, 65] {
        #assert(failed(listen(0, options: HttpServerOptions(handlerParallelism: Some(value))), HttpErrorKind.Invalid))
    }
    val arguments = args().unwrap()
    val capacity = arguments[0].parseInt().unwrap()
    val limit = if arguments[1] == "auto" { None } else { Some(arguments[1].parseInt().unwrap()) }
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: capacity, handlerParallelism: limit)))
    val shutdown = Shutdown()
    val released = AtomicInt()
    val marker = TaskLocal<Int>()
    val router = Router()
    router.get("/probe", async (request: Request) => {
        print(marker.get().unwrap())
        while released.load() == 0 {}
        Response.text(200, "ok")
    })
    router.get("/stop", async (request: Request) => {
        shutdown.request()
        Response.text(200, "stopping")
    })
    spawn blocking { val _ = readLine(); released.store(1) };
    print(listener.port())
    await withLocal(marker, 1, router.serve(listener, Some(shutdown)))
}
''', encoding='utf-8')
        cases = ((8, 'auto', 4, 4), (8, '2', 4, 2), (8, '1', 4, 1), (2, 'auto', 4, 2), (8, '4', 1, 1))
        for profile, app in self.profiles(package):
            for capacity, limit, workers, expected in cases:
                with self.subTest(profile=profile, capacity=capacity, limit=limit, workers=workers):
                    env = {**os.environ, 'LYRA_PARALLEL_WORKERS': str(workers)}
                    with running([app, str(capacity), limit], env=env) as (process, output), contextlib.ExitStack() as clients:
                        port = int(output.line())
                        connections = [clients.enter_context(socket.create_connection(('127.0.0.1', port), timeout=5))
                                       for _ in range(4)]
                        for connection in connections:
                            connection.sendall(b'GET /probe HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n')
                        for _ in range(expected):
                            self.assertEqual(output.line(), b'1\n')
                        if expected < len(connections):
                            with self.assertRaises(TimeoutError):
                                output.line(timeout=0.2)
                        process.stdin.write(b'continue\n')
                        process.stdin.flush()
                        for connection in connections:
                            with contextlib.closing(http.client.HTTPResponse(connection)) as response:
                                response.begin()
                                self.assertEqual((response.status, response.read()), (200, b'ok'))
                        self.assertEqual(exchange(port, 'GET', '/stop'), (200, 'text/plain', b'stopping'))
                        self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())

    def test_parallel_handlers_read_consistent_shared_records(self):
        package = self.root / 'handler-shared-records'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/http-handler-shared-records","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
import std.http.{Request, Router, Shutdown}
import std.sync.{AtomicInt}

struct Snapshot(val a: Int, val b: Int, val c: Int, val d: Int, val e: Int, val f: Int)

fn rendezvous(entered: AtomicInt): Unit {
    entered.fetchAdd(1)
    while entered.load() < 2 {}
}

async fn main(): Unit {
    val listener = requireHttp(listen(0, options: HttpServerOptions(handlerParallelism: Some(2))))
    val shutdown = Shutdown()
    val router = Router()
    val entered = AtomicInt()
    val first = Snapshot(1, 1, 1, 1, 1, 1)
    val second = Snapshot(2, 2, 2, 2, 2, 2)
    var shared = first
    router.get("/write", async (request: Request) => {
        rendezvous(entered)
        for index in 0..<100000 {
            shared = if index % 2 == 0 { second } else { first }
        }
        Response.text(200, "written")
    })
    router.get("/read", async (request: Request) => {
        rendezvous(entered)
        for index in 0..<100000 {
            val saved = shared
            if saved.a != saved.c || saved.c != saved.f { return Response.text(500, "torn record") }
        }
        Response.text(200, "consistent")
    })
    router.get("/stop", async (request: Request) => {
        shutdown.request()
        Response.text(200, "stopping")
    })
    print(listener.port())
    await router.serve(listener, Some(shutdown))
}
''', encoding='utf-8')
        env = {**os.environ, 'LYRA_PARALLEL_WORKERS': '2'}
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), running([app], env=env) as (process, output):
                port = int(output.line())
                with ThreadPoolExecutor(max_workers=2) as clients:
                    writer = clients.submit(exchange, port, 'GET', '/write')
                    reader = clients.submit(exchange, port, 'GET', '/read')
                    self.assertEqual(writer.result(), (200, 'text/plain', b'written'))
                    self.assertEqual(reader.result(), (200, 'text/plain', b'consistent'))
                self.assertEqual(exchange(port, 'GET', '/stop'), (200, 'text/plain', b'stopping'))
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())

    def test_router_capacity_releases_after_disconnect(self):
        package = self.root / "capacity"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http-capacity","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + '''
import std.http.{Request}
import std.http.{Router}
async fn hold(request: Request): Response {
    print("entered")
    val _ = await request.waitDisconnect(15000)
    Response.text(200, "released")
}
async fn ready(request: Request): Response { Response.text(200, "ready") }
async fn main(): Unit {
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 1)))
    val router = Router()
    router.get("/hold", (request: Request) => { hold(request) })
    router.get("/ready", (request: Request) => { ready(request) })
    print(listener.port())
    await router.serve(listener)
}
''')
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, output):
                first = socket.create_connection(("127.0.0.1", port), timeout=5)
                self.addCleanup(first.close)
                first.sendall(b"GET /hold HTTP/1.1\r\nHost: localhost\r\n\r\n")
                self.assertEqual(output.line(), b"entered\n")
                second = socket.create_connection(("127.0.0.1", port), timeout=5)
                self.addCleanup(second.close)
                second.sendall(b"GET /ready HTTP/1.1\r\nHost: localhost\r\n\r\n")
                second.settimeout(0.1)
                with self.assertRaises(socket.timeout):
                    second.recv(1)
                reset_on_close(first)
                first.close()
                second.settimeout(5)
                with contextlib.closing(http.client.HTTPResponse(second)) as response:
                    response.begin()
                    self.assertEqual((response.status, response.read()), (200, b"ready"))
                second.sendall(b"GET /ready HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
                with contextlib.closing(http.client.HTTPResponse(second)) as response:
                    response.begin()
                    self.assertEqual((response.status, response.read()), (200, b"ready"))

    def test_router_cancels_handler_after_disconnect(self):
        package = self.root / "router-disconnect"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http-router-disconnect","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + '''
import std.http.{Request, Router, Shutdown}
import std.io.{readLine}

async fn observe(worker: Task<Unit>): Unit {
    defer print("disconnect observed")
    print("handler started")
    await worker
}

async fn main(): Unit {
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 1)))
    val shutdown = Shutdown()
    val router = Router()
    router.get("/hold", async (request: Request) => {
        defer print("handler cleanup")
        val started = Channel<Unit>(1)
        val worker = spawn blocking {
            val _ = started.trySend({})
            #assert(match readLine() { Ok(Some(line)) => line == "continue", _ => false })
        }
        val _ = await started.receive()
        spawn observe(worker);
        await worker
        Response.text(200, "unexpected")
    })
    router.get("/ready", async (request: Request) => { Response.text(200, "ready") })
    router.get("/stop", async (request: Request) => {
        shutdown.request()
        Response.text(200, "stopping")
    })
    print(listener.port())
    await router.serve(listener, Some(shutdown))
}
''', encoding="utf-8")
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, output):
                with socket.create_connection(("127.0.0.1", port), timeout=5) as drop:
                    drop.sendall(b"GET /hold HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    self.assertEqual(output.line(), b"handler started\n")
                    reset_on_close(drop)
                self.assertEqual(output.line(), b"disconnect observed\n")
                with socket.create_connection(("127.0.0.1", port), timeout=5) as queued:
                    queued.sendall(b"GET /ready HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    queued.settimeout(0.1)
                    with self.assertRaises(socket.timeout):
                        queued.recv(1)
                    process.stdin.write(b"continue\n")
                    process.stdin.flush()
                    self.assertEqual(output.line(), b"handler cleanup\n")
                    queued.settimeout(5)
                    with contextlib.closing(http.client.HTTPResponse(queued)) as response:
                        response.begin()
                        self.assertEqual((response.status, response.read()), (200, b"ready"))
                self.assertEqual(exchange(port, "GET", "/stop"), (200, "text/plain", b"stopping"))
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())

    def test_slow_connections_and_a_busy_worker_do_not_block_ready_requests(self):
        package = self.root / "backpressure"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http-backpressure","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + '''
import std.http.{Request, Router}
import std.io.{readLine}
import std.os.{args}

async fn main(): Unit {
    val overload = args().unwrap().firstOrNone() == Some("overload")
    val idle: Int? = if overload { None } else { Some(2000) }
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 2, idleReadTimeoutMs: idle)))
    val router = Router()
    router.get("/hold", async (request: Request) => {
        await blocking {
            print("worker occupied")
            #assert(match readLine() { Ok(Some(line)) => line == "release", _ => false })
        }
        Response.text(200, "released")
    })
    router.get("/ready", async (request: Request) => { Response.text(200, "ready") })
    print(listener.port())
    await router.serve(listener)
}
''', encoding="utf-8")

        def connect(port, request):
            connection = socket.create_connection(("127.0.0.1", port), timeout=5)
            if request:
                connection.sendall(request)
            return connection

        def response(connection):
            with contextlib.closing(http.client.HTTPResponse(connection)) as reply:
                reply.begin()
                return reply.status, reply.getheader("Retry-After"), reply.read()

        partial = b"GET /ready HTTP/1.1\r\nHost:"
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile, phase="ready"), server(app) as (port, process, output), contextlib.ExitStack() as clients:
                slow = clients.enter_context(connect(port, partial))
                held = clients.enter_context(connect(port, b"GET /hold HTTP/1.1\r\nHost: localhost\r\n\r\n"))
                self.assertEqual(output.line(), b"worker occupied\n")
                with connect(port, b"GET /ready HTTP/1.1\r\nHost: localhost\r\n\r\n") as healthy:
                    healthy.shutdown(socket.SHUT_WR)
                    self.assertEqual(response(healthy), (200, None, b"ready"))
                process.stdin.write(b"release\n")
                process.stdin.flush()
                self.assertEqual(response(held), (200, None, b"released"))
                self.assertEqual(response(slow), (408, None, b""))
            with self.subTest(profile=profile, phase="overload"), server(app, "overload") as (port, _, _), contextlib.ExitStack() as clients:
                for _ in range(4):
                    clients.enter_context(connect(port, partial))
                with connect(port, None) as overloaded:
                    self.assertEqual(response(overloaded), (503, "1", b""))

    def test_cold_operations_and_expiration_of_unclaimed_requests(self):
        package = self.root / "claim"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http-claim","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + '''
import std.io.{readLine}

async fn main(): Unit {
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 1, claimTimeoutMs: 150)))
    val _ = listener.accept()
    print(listener.port())
    val stale = requireHttp(await listener.accept(5000))
    print(stale.target())
    await blocking { val _ = readLine() }
    #assert(failed(stale.claim(), HttpErrorKind.Closed), "an expired offer was claimed")
    val active = requireHttp(await listener.accept(5000))
    requireHttp(active.claim())
    val _ = active.respond(Response.text(500, "cold response ran"))
    await sleepMs(250)
    requireHttp(await active.respond(Response.text(200, "claimed")))
    await listener.closeAndWait()
}
''', encoding="utf-8")
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, output):
                with socket.create_connection(("127.0.0.1", port), timeout=5) as stale:
                    stale.sendall(b"GET /unclaimed HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    self.assertEqual(output.line(), b"/unclaimed\n")
                    self.assertEqual(stale.recv(1), b"")
                process.stdin.write(b"continue\n")
                process.stdin.flush()
                self.assertEqual(exchange(port, "GET", "/claimed"), (200, "text/plain", b"claimed"))
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())

    def test_keep_alive_pipeline_request_identity_and_idle_expiration(self):
        package = self.root / 'keep-alive'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/keep-alive","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
async fn main(): Unit {
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 1, maxBodyBytes: 1048576,
        maxRequestBytes: 2097152, keepAliveTimeoutMs: 200, maxRequestsPerConnection: Some(3))))
    print(listener.port())
    val first = requireHttp(await listener.accept(5000))
    #assert(first.target() == "/first" && first.body().size == 200000)
    requireHttp(await first.respond(Response.bytes(200, "application/octet-stream", first.body())))
    for index in 2..3 {
        val next = requireHttp(await listener.accept(5000))
        first.close()
        await first.closeAndWait()
        #assert(first.target() == "/first" && first.body().size == 200000)
        #assert(failed(await first.respond(Response.text(200, "stale")), HttpErrorKind.Closed))
        #assert(next.target() == "/${index}")
        requireHttp(await next.respond(Response.text(200, "${index}")))
    }
    for index in 0..<4 {
        val request = requireHttp(await listener.accept(5000))
        requireHttp(await request.respond(Response.text(200, request.target())))
    }
    #assert(failed(await listener.accept(5000), HttpErrorKind.TooLarge))
    await listener.closeAndWait()
}
''', encoding='utf-8')

        def read_response(stream):
            status = int(stream.readline().split()[1])
            headers = {}
            while line := stream.readline().rstrip(b'\r\n'):
                name, value = line.split(b':', 1)
                headers[name.lower()] = value.strip()
            body = stream.read(int(headers.get(b'content-length', b'0')))
            return status, headers, body

        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, _):
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection, connection.makefile('rb') as stream:
                    body = bytes(range(250)) * 800
                    connection.sendall(b'POST /first HTTP/1.1\r\nHost: localhost\r\nContent-Length: 200000\r\n\r\n' + body)
                    status, headers, received = read_response(stream)
                    self.assertEqual((status, headers[b'connection'], received), (200, b'keep-alive', body))
                    connection.sendall(b'GET /2 HTTP/1.1\r\nHost: localhost\r\n\r\nGET /3 HTTP/1.1\r\nHost: localhost\r\n\r\n')
                    status, headers, received = read_response(stream)
                    self.assertEqual((status, headers[b'connection'], received), (200, b'keep-alive', b'2'))
                    status, headers, received = read_response(stream)
                    self.assertEqual((status, headers[b'connection'], received), (200, b'close', b'3'))
                    self.assertEqual(stream.read(1), b'')
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection, connection.makefile('rb') as stream:
                    connection.sendall(b'GET /old HTTP/1.0\r\n\r\n')
                    status, headers, received = read_response(stream)
                    self.assertEqual((status, headers[b'connection'], received), (200, b'close', b'/old'))
                    self.assertEqual(stream.read(1), b'')
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection, connection.makefile('rb') as stream:
                    connection.sendall(b'GET /old-persistent HTTP/1.0\r\nConnection: keep-alive\r\n\r\n')
                    status, headers, received = read_response(stream)
                    self.assertEqual((status, headers[b'connection'], received), (200, b'keep-alive', b'/old-persistent'))
                    connection.sendall(b'GET /close HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n')
                    status, headers, received = read_response(stream)
                    self.assertEqual((status, headers[b'connection'], received), (200, b'close', b'/close'))
                    self.assertEqual(stream.read(1), b'')
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection, connection.makefile('rb') as stream:
                    connection.sendall(b'GET /idle HTTP/1.1\r\nHost: localhost\r\n\r\n')
                    self.assertEqual(read_response(stream)[2], b'/idle')
                    self.assertEqual(stream.read(1), b'')
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection, connection.makefile('rb') as stream:
                    connection.sendall(b'POST /large HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1048577\r\n\r\n')
                    self.assertEqual(read_response(stream)[0], 413)
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())

    def test_default_keep_alive_does_not_limit_requests_per_connection(self):
        package = self.root / 'unlimited-keep-alive'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/unlimited-keep-alive","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
async fn main(): Unit {
    val listener = requireHttp(listen(0))
    print(listener.port())
    for index in 0..<1001 {
        val request = requireHttp(await listener.accept(5000))
        requireHttp(await request.respond(Response.text(200, index.toString())))
    }
    await listener.closeAndWait()
}
''', encoding='utf-8')

        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, _):
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection, connection.makefile('rb') as stream:
                    for index in range(1001):
                        connection.sendall(b'GET / HTTP/1.1\r\nHost: localhost\r\n\r\n')
                        status = int(stream.readline().split()[1])
                        headers = {}
                        while line := stream.readline().rstrip(b'\r\n'):
                            name, value = line.split(b':', 1)
                            headers[name.lower()] = value.strip()
                        body = stream.read(int(headers[b'content-length']))
                        self.assertEqual((status, headers[b'connection'], body), (200, b'keep-alive', str(index).encode()))
                    self.assertEqual(stream.read(1), b'')
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())

    def test_handler_bounds_failure_does_not_stop_the_server(self):
        package = self.root / "handler-error"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/handler-error","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + '''
import std.http.{Request}
import std.http.{Router}
async fn main(): Unit {
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 1)))
    val router = Router()
    router.get("/fail", async (request: Request) => {
        defer print("handler cleanup")
        Response.text(200, ["one"][1])
    })
    router.get("/ready", async (request: Request) => { Response.text(200, "ready") })
    print(listener.port())
    await router.serve(listener)
}
''', encoding="utf-8")
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, _, output):
                self.assertEqual(exchange(port, "GET", "/fail")[0], 500)
                self.assertEqual(output.line().strip(), b"handler cleanup")
                self.assertEqual(exchange(port, "GET", "/ready"), (200, "text/plain", b"ready"))

    def test_stream_request_head_backpressure_limits_and_keep_alive(self):
        package = self.root / 'upload'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/upload","version":"1.0.0"}', encoding='utf-8')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
import std.http.{Request, Router}
import std.io.{readLine}

async fn upload(request: Request): Response {
    #assert(request.bodyStreaming())
    if request.target() == "/gated" {
        print("upload entered")
        val first = spawn request.readBody()
        await sleepMs(0)
        #assert(failed(await request.readBody(), HttpErrorKind.Busy))
        print("waiting for first chunk")
        #assert(requireHttp(await first) == Some("x".toBytes()))
        print("first chunk received")
    }
    var count = if request.target() == "/gated" { 1 } else { 0 }
    while true {
        match await request.readBody() {
            Ok(Some(chunk)) => { #assert(chunk.size <= 8192); count += chunk.size },
            Ok(None) => break,
            Err(error) => { print(error.message()); return Response.text(400, "invalid body") },
        }
    }
    #assert(requireHttp(await request.readBody()) == None)
    Response.text(200, "${count}")
}

async fn main(): Unit {
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 2, requestTimeoutMs: 15000,
        idleReadTimeoutMs: Some(1000), maxBodyBytes: 10485760, maxRequestBytes: 16777216, streamRequestBody: true)))
    val routes = Router()
    routes.post("/gated", upload)
    routes.post("/chunked", upload)
    routes.post("/oversized", upload)
    routes.post("/reject", async (request: Request) => { Response.text(415, "rejected") })
    routes.post("/cancel", async (request: Request) => {
        val reading = spawn request.readBody()
        await sleepMs(0)
        #assert(failed(await request.readBody(), HttpErrorKind.Busy))
        print("waiting for cancellation")
        await blocking { val _ = readLine() }
        reading.cancel()
        #assert(match awaitOutcome(reading) { Cancelled(_) => true, _ => false })
        Response.text(200, "must not write")
    })
    routes.get("/ok", async (request: Request) => {
        #assert(requireHttp(await request.readBody()) == None)
        Response.text(200, "ok")
    })
    print(listener.port())
    await routes.serve(listener)
}
''', encoding='utf-8')
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, output):
                with contextlib.closing(http.client.HTTPConnection('127.0.0.1', port, timeout=5)) as connection:
                    length = 10 * 1024 * 1024
                    connection.putrequest('POST', '/gated')
                    connection.putheader('Content-Length', str(length))
                    connection.endheaders()
                    self.assertEqual(output.line(), b'upload entered\n')
                    self.assertEqual(output.line(), b'waiting for first chunk\n')
                    connection.send(b'x')
                    self.assertEqual(output.line(), b'first chunk received\n')
                    block = bytes(range(256)) * 256
                    connection.send(block[1:])
                    for _ in range(159):
                        connection.send(block)
                    response = connection.getresponse()
                    self.assertEqual((response.status, response.getheader('Connection'), response.read()), (200, 'keep-alive', str(length).encode()))
                    socket_before = connection.sock
                    connection.request('POST', '/chunked', iter([b'a', b'\x00xyz', b'last']), encode_chunked=True)
                    response = connection.getresponse()
                    self.assertEqual((response.status, response.read()), (200, b'9'))
                    self.assertIs(connection.sock, socket_before)
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection:
                    connection.sendall(b'POST /reject HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4096\r\n\r\n')
                    with contextlib.closing(http.client.HTTPResponse(connection)) as response:
                        response.begin()
                        self.assertEqual((response.status, response.getheader('Connection'), response.read()), (415, 'close', b'rejected'))
                    connection.sendall(b'a' * 4096)
                    connection.shutdown(socket.SHUT_WR)
                    self.assertEqual(connection.recv(1), b'')
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection:
                    connection.sendall(b'POST /oversized HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10485761\r\n\r\n')
                    with contextlib.closing(http.client.HTTPResponse(connection)) as response:
                        response.begin()
                        self.assertEqual((response.status, response.read()), (413, b''))
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection:
                    connection.sendall(b'POST /chunked HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\na00001\r\n')
                    with contextlib.closing(http.client.HTTPResponse(connection)) as response:
                        response.begin()
                        self.assertEqual((response.status, response.read()), (413, b''))
                self.assertEqual(output.line(), b'request.readBody: HTTP message exceeds its size limit\n')
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection:
                    connection.sendall(b'POST /chunked HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n')
                    with contextlib.closing(http.client.HTTPResponse(connection)) as response:
                        response.begin()
                        self.assertEqual((response.status, response.read()), (408, b''))
                    self.assertEqual(output.line(), b'request.readBody: HTTP operation timed out\n')
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection:
                    connection.sendall(b'POST /cancel HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n\r\n')
                    self.assertEqual(output.line(), b'waiting for cancellation\n')
                    process.stdin.write(b'cancel\n')
                    process.stdin.flush()
                    self.assertEqual(connection.recv(1), b'')
                self.assertEqual(exchange(port, 'GET', '/ok'), (200, 'text/plain', b'ok'))
                self.assertIsNone(process.poll())

    def test_streamed_response_backpressure_cancellation_and_producer_failure(self):
        package = self.root / 'streaming'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/streaming","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
import std.http.{Request, Router, ResponseWriter}
import std.io.{readBytes, readLine}
import std.os.{args}

async fn main(): Unit {
    val arguments = match args() { Ok(value) => value, Err(error) => throw Exception(error.message()) }
    val chunk = match readBytes(arguments[0]) { Ok(value) => value, Err(error) => throw Exception(error.message()) }
    val writers: List<ResponseWriter> = []
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 2)))
    val router = Router()
    router.get("/stream", async (request: Request) => {
        Response.stream(200, "application/octet-stream", async (writer: ResponseWriter) => {
            writers.add(writer)
            defer print("producer-cleanup")
            (await writer.write("A".toBytes()))?
            print("first-written")
            await blocking { #assert(match readLine() { Ok(Some(value)) => value == "continue", _ => false }) }
            (await writer.write("".toBytes()))?
            for index in 0..<160 { (await writer.write(chunk))? }
            print("body-complete")
            Ok({})
        })
    })
    router.get("/cancel", async (request: Request) => {
        Response.stream(200, "application/octet-stream", async (writer: ResponseWriter) => {
            writers.add(writer)
            defer print("stream-cancelled")
            (await writer.write("A".toBytes()))?
            print("stream-waiting")
            await sleepMs(30000)
            Ok({})
        })
    })
    router.get("/fail", async (request: Request) => {
        Response.stream(200, "application/octet-stream", async (writer: ResponseWriter) => {
            writers.add(writer)
            (await writer.write("A".toBytes()))?
            throw Exception("producer failed")
        })
    })
    router.get("/ready", async (request: Request) => {
        for writer in writers { #assert(failed(await writer.write("stale".toBytes()), HttpErrorKind.Closed)) }
        Response.text(200, "ready")
    })
    print(listener.port())
    await router.serve(listener)
}
''', encoding='utf-8')
        payload = self.root / 'chunk.bin'
        chunk = bytes(range(256)) * 256
        payload.write_bytes(chunk)
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app, payload) as (port, process, output):
                with contextlib.closing(http.client.HTTPConnection('127.0.0.1', port, timeout=8)) as connection:
                    connection.connect()
                    connection.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
                    connection.request('GET', '/stream')
                    identity = connection.sock
                    response = connection.getresponse()
                    self.assertEqual((response.status, response.getheader('Transfer-Encoding')), (200, 'chunked'))
                    self.assertEqual(response.read(1), b'A')
                    self.assertEqual(output.line(), b'first-written\n')
                    process.stdin.write(b'continue\n')
                    process.stdin.flush()
                    with self.assertRaises(queue.Empty):
                        output.pending.get(timeout=0.15)
                    self.assertEqual(response.read(), chunk * 160)
                    self.assertEqual(output.line(), b'body-complete\n')
                    self.assertEqual(output.line(), b'producer-cleanup\n')
                    connection.request('HEAD', '/stream')
                    response = connection.getresponse()
                    self.assertEqual((response.status, response.read()), (200, b''))
                    connection.request('GET', '/ready')
                    response = connection.getresponse()
                    self.assertEqual((response.status, response.read()), (200, b'ready'))
                    self.assertIs(connection.sock, identity)
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection:
                    connection.sendall(b'GET /cancel HTTP/1.1\r\nHost: localhost\r\n\r\n')
                    response = http.client.HTTPResponse(connection)
                    response.begin()
                    self.assertEqual(response.read(1), b'A')
                    self.assertEqual(output.line(), b'stream-waiting\n')
                    reset_on_close(connection)
                    response.close()
                self.assertEqual(output.line(), b'stream-cancelled\n')
                self.assertEqual(exchange(port, 'GET', '/ready'), (200, 'text/plain', b'ready'))
                with contextlib.closing(http.client.HTTPConnection('127.0.0.1', port, timeout=5)) as connection:
                    connection.request('GET', '/fail')
                    response = connection.getresponse()
                    self.assertEqual(response.status, 200)
                    with self.assertRaises(http.client.IncompleteRead):
                        response.read()
                self.assertEqual(exchange(port, 'GET', '/ready'), (200, 'text/plain', b'ready'))
                self.assertIsNone(process.poll())

    def test_router_shutdown_drains_active_requests_before_stopping(self):
        package = self.root / "shutdown"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http-shutdown","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + '''
import std.http.{Request}
import std.http.{Router}
import std.http.{Shutdown}
import std.io.{readLine}

async fn main(): Unit {
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 4, graceMs: 1000)))
    val router = Router()
    router.get("/delayed", async (request: Request) => {
        print("handler-started")
        defer print("handler-cleanup")
        await sleepMs(80)
        Response.text(200, "done")
    })
    val shutdown = Shutdown()
    val service = spawn router.serve(listener, Some(shutdown))
    print(listener.port())
    await blocking { #assert(match readLine() { Ok(Some(line)) => line == "stop", _ => false }) }
    shutdown.request()
    await service
    print("server-stopped")
}
''', encoding="utf-8")
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, output):
                connection = socket.create_connection(("127.0.0.1", port), timeout=5)
                self.addCleanup(connection.close)
                connection.sendall(b"GET /delayed HTTP/1.1\r\nHost: localhost\r\n\r\n")
                try:
                    started = output.line()
                except TimeoutError:
                    status = process.poll()
                    if status is None:
                        process.terminate()
                        status = process.wait(timeout=5)
                    self.fail(f"handler did not start (exit {status}): {process.stderr.read().decode(errors='replace')}")
                self.assertEqual(started, b"handler-started\n")
                process.stdin.write(b"stop\n")
                process.stdin.flush()
                response = http.client.HTTPResponse(connection)
                response.begin()
                self.assertEqual((response.status, response.read()), (200, b"done"))
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())
                self.assertEqual(output.remaining(), b"handler-cleanup\nserver-stopped\n")

    def test_shutdown_cancels_at_grace_deadline_and_joins_native_work(self):
        package = self.root / 'shutdown-deadline'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/http-shutdown-deadline","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
import std.http.{Request, Router, Shutdown}
import std.io.{readLine}

async fn observe(task: Task<Unit>): Unit {
    defer print("observer stopped")
    print("observer started")
    await task
}

async fn main(): Unit {
    val listener = requireHttp(listen(0, options: HttpServerOptions(capacity: 2, graceMs: 0)))
    val shutdown = Shutdown()
    val router = Router()
    router.get("/hold", async (request: Request) => {
        defer print("handler released")
        taskGroup {
            val ready = Channel<Unit>(1)
            val waiting = spawn blocking {
                defer print("worker released")
                val _ = ready.trySend({})
                #assert(match readLine() { Ok(Some(line)) => line == "continue", _ => false })
            }
            val _ = await ready.receive()
            spawn observe(waiting);
            await waiting
        };
        Response.text(200, "unexpected response")
    })
    router.get("/stop", async (request: Request) => {
        shutdown.request()
        Response.text(200, "stopping")
    })
    print(listener.port())
    await router.serve(listener, Some(shutdown))
    print("stopped")
}
''', encoding='utf-8')
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, output):
                with socket.create_connection(('127.0.0.1', port), timeout=5) as held:
                    held.sendall(b'GET /hold HTTP/1.1\r\nHost: localhost\r\n\r\n')
                    self.assertEqual(output.line(), b'observer started\n')
                    with socket.create_connection(('127.0.0.1', port), timeout=5) as stop:
                        stop.sendall(b'GET /stop HTTP/1.1\r\nHost: localhost\r\n\r\n')
                        self.assertEqual(output.line(), b'observer stopped\n')
                        self.assertIsNone(process.poll())
                        process.stdin.write(b'continue\n')
                        process.stdin.flush()
                        self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())
                        self.assertEqual(output.remaining(), b'worker released\nhandler released\nstopped\n')

    def test_mount_routes_across_modules_and_commit_atomically(self):
        package = self.root / 'mounted'
        (package / 'src/handlers').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/mounted","version":"1.0.0"}')
        (package / 'src/handlers/routes.ly').write_text('''
import std.http.{Request, Response, RouteRegistration}

pub fn teamRoute(prefix: String): RouteRegistration {
    RouteRegistration("GET", "/teams/{name}", async (request: Request): Response => {
        Response.text(200, prefix + request.path("name").unwrap())
    })
}

pub fn genericRoute(): RouteRegistration {
    RouteRegistration("GET", "/{section}/current", async (request: Request): Response => {
        Response.text(200, request.path("section").unwrap())
    })
}

pub fn postRoute(): RouteRegistration {
    RouteRegistration("POST", "/teams/{name}", async (request: Request): Response => {
        Response.text(201, request.path("name").unwrap())
    })
}
''')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
import std.http.{Router, Request, RouteRegistration}
import std.text.{StringOps}
import self.handlers.{teamRoute, genericRoute, postRoute}

async fn main(): Unit {
    val router = Router()
    val team = teamRoute("team:")
    val atomic = RouteRegistration("GET", "/atomic", async (request: Request): Response => { Response.text(200, "atomic") })
    router.mount([atomic, team, genericRoute(), postRoute()])
    router.get("/teams/current", async (request: Request) => { Response.text(200, "literal") })
    val conflict = Router()
    conflict.get("/teams/{other}", async (request: Request) => { Response.text(200, "manual") })
    val rejected = try { conflict.mount([atomic, team]); false } catch error: Exception {
        #assert(error.message.startsWith("conflicting HTTP routes: GET /teams/{other} (manual registration) and GET /teams/{name}"))
        true
    }
    #assert(rejected)
    conflict.get("/atomic", async (request: Request) => { Response.text(200, "still available") })
    val listener = requireHttp(listen(0))
    print(listener.port())
    await router.serve(listener)
}
''', encoding='utf-8')
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, _, _):
                for method, target, status, body in [
                    ('GET', '/teams/alpha', 200, b'team:alpha'),
                    ('GET', '/teams/current', 200, b'literal'),
                    ('GET', '/otherSection/current', 200, b'otherSection'),
                    ('POST', '/teams/current', 201, b'current'),
                    ('GET', '/other', 404, b'not found'),
                ]:
                    self.assertEqual(exchange(port, method, target)[::2], (status, body))

    def test_bind_methods_head_and_allow(self):
        package = self.root / "methods"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http-methods","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + '''
import std.http.{Request}
import std.http.{Router}

async fn main(): Unit {
    #assert(failed(listen(-1), HttpErrorKind.Invalid), "invalid port")
    #assert(failed(listen(0, host: "not an address"), HttpErrorKind.Invalid), "invalid address")
    val listener = requireHttp(listen(0, host: "0.0.0.0"))
    #assert(match listen(listener.port(), host: "0.0.0.0") {
        Err(error) => match error.kind { HttpErrorKind.System(_) => true, _ => false },
        Ok(other) => { other.close(); false },
    }, "bind conflict")
    val router = Router()
    router.get("/fallback", async (request: Request) => { Response.text(200, "body") })
    router.get("/item", async (request: Request) => { Response.text(200, "get") })
    router.head("/item", async (request: Request) => { Response.text(202, "explicit") })
    router.put("/item", async (request: Request) => { Response.bytes(201, "application/octet-stream", request.body()) })
    router.delete("/item", async (request: Request) => { Response.text(204, "") })
    router.route("OPTIONS", "/item", async (request: Request) => {
        Response.text(200, "options").withHeader("Access-Control-Allow-Origin", "*")
    })
    print(listener.port())
    await router.serve(listener)
}
''', encoding="utf-8")
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, _, _):
                def request(method, path, body=None):
                    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                    try:
                        connection.request(method, path, body=body)
                        response = connection.getresponse()
                        return response.status, dict(response.getheaders()), response.read()
                    finally:
                        connection.close()

                status, fields, body = request("HEAD", "/fallback")
                self.assertEqual((status, fields["Content-Length"], body), (200, "4", b""))
                status, fields, body = request("HEAD", "/item")
                self.assertEqual((status, fields["Content-Length"], body), (202, "8", b""))
                status, fields, body = request("POST", "/item")
                self.assertEqual((status, fields["Allow"]), (405, "GET, HEAD, PUT, DELETE, OPTIONS"))
                status, fields, body = request("PUT", "/item", b"\xff\x00")
                self.assertEqual((status, fields["Content-Type"], body), (201, "application/octet-stream", b"\xff\x00"))
                status, fields, body = request("DELETE", "/item")
                self.assertEqual((status, "Content-Length" in fields, body), (204, False, b""))
                status, fields, body = request("OPTIONS", "/item")
                self.assertEqual((status, fields["Access-Control-Allow-Origin"], body), (200, "*", b"options"))
                self.assertEqual(request("DELETE", "/missing")[0], 404)

    def test_wide_router_matches_complete_paths_and_keeps_handler_snapshots(self):
        package = self.root / 'wide-router'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/http-wide-router","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
import std.http.{Request, RouteRegistration, Router, serve}

fn catalogRoute(index: Int): RouteRegistration {
    RouteRegistration("GET", "/catalog/branch-${index}/items/{item}", async (request: Request): Response => {
        Response.text(200, "${index}:" + request.path("item").unwrap())
    })
}

async fn marker(request: Request): Response { Response.text(200, "marker") }

async fn main(): Unit {
    val router = Router()
    val catalog: List<RouteRegistration> = []
    for index in 0..<1024 { catalog.add(catalogRoute(index)) }
    router.mount(catalog)

    router.post("/select/{posted}/done", async (request: Request) => { Response.text(201, request.path("posted").unwrap()) })
    router.delete("/select/fixed/done", marker)
    router.get("/select/{result}/done", marker)
    router.options("/select/fixed/done", marker)
    router.head("/select/{selected}/done", async (request: Request) => { Response.text(202, request.path("selected").unwrap()) })
    router.get("/select/fixed/done", async (request: Request) => { Response.text(200, "literal") })
    router.post("/select/fixed/done", marker)
    router.patch("/select/{other}/done", marker)
    router.get("/select/{fallback}/complete", async (request: Request) => { Response.text(200, request.path("fallback").unwrap()) })

    router.get("/priority/{first}/marked/tail", marker)
    router.get("/priority/fixed/{second}/{third}", async (request: Request) => { Response.text(200, request.path("second").unwrap()) })

    router.mount([RouteRegistration("GET", "/escape/caf%C3%A9/a%2Fb/{captured}", async (request: Request): Response => {
        Response.text(200, request.path("captured").unwrap())
    }, origin: "primary lookup")])
    val aliasConflict = try {
        router.mount([
            RouteRegistration("GET", "/leaked-alias", marker),
            RouteRegistration("GET", "/escape/%63af%c3%a9/a%2fb/{different}", marker, origin: "alias lookup"),
        ])
        false
    } catch error: Exception {
        #assert(error.message == "conflicting HTTP routes: GET /escape/caf%C3%A9/a%2Fb/{captured} (primary lookup) and GET /escape/%63af%c3%a9/a%2fb/{different} (alias lookup)")
        true
    }
    #assert(aliasConflict)
    val batchConflict = try {
        router.mount([
            RouteRegistration("POST", "/leaked-batch/{first}", marker),
            RouteRegistration("POST", "/leaked-batch/{second}", marker),
        ])
        false
    } catch error: Exception {
        #assert(error.message == "conflicting HTTP routes: POST /leaked-batch/{first} (manual registration) and POST /leaked-batch/{second} (manual registration)")
        true
    }
    #assert(batchConflict)

    val previous = router.handler()
    router.mount([
        RouteRegistration("GET", "/mounted-later", marker),
        RouteRegistration("GET", "/catalog/branch-512/items/fixed", marker),
    ])
    val current = router.handler()
    val listener = requireHttp(listen(0))
    print(listener.port())
    await serve(listener, (request: Request) => {
        if request.queryAll("previous").size == 0 { current(request) } else { previous(request) }
    })
}
''', encoding='utf-8')
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, _, _):
                for index in (0, 17, 511, 1023):
                    path = f'/catalog/branch-{index}/items/part'
                    self.assertEqual(exchange(port, 'GET', path)[::2], (200, f'{index}:part'.encode()))
                for method, target, status, body in (
                    ('GET', '/catalog/branch-1024/items/part', 404, b'not found'),
                    ('GET', '/catalog/branch-17/items/', 404, b'not found'),
                    ('GET', '/select/fixed/complete', 200, b'fixed'),
                    ('GET', '/select/fixed/done', 200, b'literal'),
                    ('POST', '/select/other/done', 201, b'other'),
                    ('HEAD', '/select/fixed/done', 202, b''),
                    ('GET', '/priority/fixed/marked/tail', 200, b'marked'),
                    ('GET', '/escape/%63af%c3%a9/a%2fb/x%2Fy+z?key=value', 200, b'x/y+z'),
                    ('GET', '/escape/caf%C3%A9/a/b/part', 404, b'not found'),
                    ('GET', '/leaked-alias', 404, b'not found'),
                    ('POST', '/leaked-batch/part', 404, b'not found'),
                    ('GET', '/mounted-later', 200, b'marker'),
                    ('GET', '/mounted-later?previous=1', 404, b'not found'),
                    ('GET', '/catalog/branch-512/items/fixed', 200, b'marker'),
                    ('GET', '/catalog/branch-512/items/fixed?previous=1', 200, b'512:fixed'),
                ):
                    with self.subTest(method=method, target=target):
                        self.assertEqual(exchange(port, method, target)[::2], (status, body))
                with contextlib.closing(http.client.HTTPConnection('127.0.0.1', port, timeout=5)) as connection:
                    connection.request('PUT', '/select/fixed/done')
                    response = connection.getresponse()
                    self.assertEqual((response.status, response.getheader('Allow'), response.read()),
                                     (405, 'POST, DELETE, GET, HEAD, OPTIONS, PATCH', b'method not allowed'))

    def test_router_prefix_wildcards_metadata_and_fallback_handlers(self):
        package = self.root / 'router-api'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/http-router-api","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
import std.http.{Request, RouteRegistration, Router, serve}
import std.text.{StringOps}

async fn marker(request: Request): Response { Response.text(200, "marker") }

async fn catchAll(request: Request): Response {
    val route = request.routeInfo().unwrap()
    #assert(route.path == "/café/{team}/assets/{*rest}")
    #assert(route.name == Some("assets") && route.origin == "framework routes")
    #assert(request.path("rest") == None && request.pathRest("team") == None)
    val parts = request.pathRest("rest").unwrap()
    var body = request.path("team").unwrap()
    for part in parts { body = body + "[" + part + "]" }
    Response.text(200, body)
}

async fn main(): Unit {
    val router = Router()
    router.mount("/café/{team}/", [
        RouteRegistration("POST", "/assets/{file}", marker),
        RouteRegistration("GET", "/assets/{*rest}", catchAll, origin: "framework routes", name: Some("assets")),
        RouteRegistration("GET", "/assets/{file}", async (request: Request): Response => {
            Response.text(200, "param:" + request.path("file").unwrap())
        }),
        RouteRegistration("GET", "/assets/readme", async (request: Request): Response => { Response.text(200, "literal") }),
        RouteRegistration("GET", "/assets/fixed/ready", marker),
        RouteRegistration("HEAD", "/assets/{file}", async (request: Request): Response => { Response.text(202, "head") }),
        RouteRegistration("OPTIONS", "/assets/readme", marker),
    ])
    router.mount("/", [RouteRegistration("GET", "/root", marker)])
    val listed = router.routes()
    #assert(listed.size == 8 && listed[1].name == Some("assets"))
    #assert(listed[1].path == "/café/{team}/assets/{*rest}" && listed[2].name == None)
    #assert(listed[7].path == "/root")
    val old = router.handler()

    val conflict = try {
        router.mount("/caf%C3%A9/{group}", [
            RouteRegistration("GET", "/leaked-route", marker),
            RouteRegistration("GET", "/assets/{*suffix}", marker),
        ])
        false
    } catch error: Exception {
        #assert(error.message.startsWith("conflicting HTTP routes: GET /café/{team}/assets/{*rest}"))
        true
    }
    #assert(conflict)
    for pattern in ["/invalid/{*rest}/end", "/invalid/{team}", "/invalid/{*team}"] {
        val invalid = try {
            router.mount("/café/{team}", [RouteRegistration("GET", pattern, marker)])
            false
        } catch error: Exception { error.message.startsWith("invalid HTTP route: ") }
        #assert(invalid)
    }

    router.notFound(async (request: Request): Response => {
        #assert(request.routeInfo() == None)
        Response.text(404, "custom 404")
    })
    router.methodNotAllowed(async (request: Request, methods: FrozenList<String>): Response => {
        #assert(request.routeInfo() == None)
        var body = ""
        for method in methods { body = body + "[" + method + "]" }
        Response.text(405, body).withHeader("allow", "wrong").withHeader("ALLOW", "wrong again").withHeader("X-Custom", "yes")
    })
    router.get("/later", marker)
    #assert(listed.size == 8 && router.routes().size == 9)
    val current = router.handler()
    val listener = requireHttp(listen(0))
    print(listener.port())
    await serve(listener, async (request: Request): Response => {
        val response = if request.queryAll("old").size == 0 { await current(request) } else { await old(request) }
        if let Some(route) = request.routeInfo() { response.withHeader("X-Route-Method", route.method) } else { response }
    })
}
''', encoding='utf-8')
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, _, _):
                base = '/caf%C3%A9/demo'
                for target, status, body in (
                    (base + '/assets/readme', 200, b'literal'),
                    (base + '/assets/fixed', 200, b'param:fixed'),
                    (base + '/assets/fixed/missing', 200, b'demo[fixed][missing]'),
                    (base + '/assets/a%2Fb/c//', 200, b'demo[a/b][c][][]'),
                    (base + '/assets/', 200, b'demo'),
                    (base + '/assets', 404, b'custom 404'),
                    (base + '/leaked-route', 404, b'custom 404'),
                    ('/root', 200, b'marker'),
                    ('/later', 200, b'marker'),
                    ('/later?old=1', 404, b'not found'),
                ):
                    with self.subTest(target=target):
                        self.assertEqual(exchange(port, 'GET', target)[::2], (status, body))
                with contextlib.closing(http.client.HTTPConnection('127.0.0.1', port, timeout=5)) as connection:
                    for path, status, registered in (
                        ('/assets/readme', 202, 'HEAD'),
                        ('/assets/a/b', 200, 'GET'),
                    ):
                        connection.request('HEAD', base + path)
                        response = connection.getresponse()
                        self.assertEqual((response.status, response.getheader('X-Route-Method'), response.read()),
                                         (status, registered, b''))
                    for query, custom, body in (
                        ('', 'yes', b'[POST][GET][HEAD][OPTIONS]'),
                        ('?old=1', None, b'method not allowed'),
                    ):
                        connection.request('PUT', base + '/assets/readme' + query)
                        response = connection.getresponse()
                        allow = [value for name, value in response.getheaders() if name.lower() == 'allow']
                        self.assertEqual((response.status, allow, response.getheader('X-Custom'), response.read()),
                                         (405, ['POST, GET, HEAD, OPTIONS'], custom, body))

    def test_shared_listener_and_request_lifetimes(self):
        package = self.root / "lifetimes"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http-lifetimes","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + '''
import std.http.{Request}

async fn raceListener(): Unit {
    val listener = requireHttp(listen(0))
    val accepting = spawn listener.accept(20)
    val closing = parallel { listener.close() }
    await closing
    val accepted = await accepting
    #assert(failed(accepted, HttpErrorKind.Timeout) || failed(accepted, HttpErrorKind.Closed), "accept sees timeout or concurrent close")
    listener.close()
    await listener.closeAndWait()
    val closed = await listener.accept(0)
    #assert(failed(closed, HttpErrorKind.Closed), "close releases the listener once")
}

fn sent(result: Result<Unit, HttpError>): Bool {
    match result {
        Ok(_) => true,
        Err(error) => {
            #assert(error.kind == HttpErrorKind.Busy || error.kind == HttpErrorKind.Closed, "competing response is rejected")
            false
        },
    }
}

async fn main(): Unit {
    for attempt in 0..<8 { await raceListener() }
    val listener = requireHttp(listen(0))
    print(listener.port())
    requireHttp(await listener.withAccepted<Unit>(5000, async (request: Request) => {
        val first = spawn request.respond(Response.text(200, "first"))
        val second = spawn request.respond(Response.text(200, "second"))
        val firstSent = sent(await first)
        val secondSent = sent(await second)
        #assert(firstSent != secondSent, "exactly one response uses the socket")
    }))
    await listener.closeAndWait()
}
''', encoding="utf-8")
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, _):
                status, media_type, body = exchange(port, "GET", "/")
                self.assertEqual((status, media_type), (200, "text/plain"))
                self.assertIn(body, (b"first", b"second"))
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())

    def test_http1_upgrade_preserves_buffered_bytes_and_owns_duplex_transport(self):
        package = self.root / 'upgrade'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/http-upgrade","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + r'''
import std.http.{Request, Router, listenTls, serveTransport}
import std.io.{ByteBuffer, ByteView, readBytes, readExactAsync, writeAllAsync}
import std.net.{IpAddress, Listener as NetListener, SocketAddress, TcpListener, Transport, withTcpListener}
import std.os.{args}

const protocol: String = "packet/One"

async fn echo(transport: dyn Transport): Unit {
    val before = ByteBuffer(5)
    (await readExactAsync(transport, before.writable())).unwrap()
    #assert(before.view().snapshot().unwrap() == b"\x00\xffone")
    val writing = spawn writeAllAsync(transport, before.view())
    val after = ByteBuffer(5)
    (await readExactAsync(transport, after.writable())).unwrap()
    (await writing).unwrap()
    #assert(after.view().snapshot().unwrap() == b"two\xff\x00")
    (await writeAllAsync(transport, after.view())).unwrap()
}

async fn suspend(transport: dyn Transport): Unit {
    defer { print(if Task.cancelled() { "upgrade cancelled" } else { "upgrade ended" }) }
    print("upgrade entered")
    val never = Channel<Unit>(0)
    val _ = await never.receive()
}

async fn unexpected(transport: dyn Transport): Unit { throw Exception("the rejected upgrade callback ran") }

async fn main(): Result<Unit, Error> {
    val values = args()?
    val mode = values[0]
    // Each protocol case opens a connection whose close can still be pending when the next case begins.
    val options = HttpServerOptions(capacity: 16, enableHttp2: false, streamRequestBody: mode != "tcp")
    val router = Router()
    router.get("/duplex", async (request: Request): Response => {
        if !request.upgradeRequested(protocol) { return Response.text(400, "protocol not offered") }
        #assert(request.upgradeRequested("ignored") && !request.upgradeRequested("packet/one"))
        if request.bodyStreaming() { #assert((await request.readBody()).unwrap() == None) }
        else { #assert(request.body().size == 0) }
        Response.upgrade(protocol, echo).withHeader("X-Protocol-Info", "kept")
    })
    router.get("/decline", async (request: Request): Response => {
        #assert(request.upgradeRequested(protocol))
        Response.text(200, "still HTTP")
    })
    router.get("/unoffered", async (request: Request): Response => { Response.upgrade("packet/Two", unexpected) })
    router.get("/reserved", async (request: Request): Response => {
        Response.upgrade(protocol, unexpected).withHeader("Content-Length", "1")
    })
    router.get("/cancel", async (request: Request): Response => { Response.upgrade(protocol, suspend) })
    router.get("/ready", async (request: Request): Response => { Response.text(200, "ready") })
    if mode == "transport" {
        val address = SocketAddress(IpAddress.parse("127.0.0.1")?, 0)
        (await withTcpListener<Unit>(address, async (tcp: TcpListener): Unit => {
            print(tcp.localAddress().port)
            requireHttp(await serveTransport(tcp as dyn NetListener, router.handler(), options: options))
        }))?
    } else {
        val listener = if mode == "tls" {
            listenTls(0, readBytes(values[1])?, readBytes(values[2])?, options: options)?
        } else { listen(0, options: options)? }
        print(listener.port())
        await router.serve(listener)
    }
    Ok({})
}
''', encoding='utf-8')
        modes = [('tcp', (), None), ('transport', (), None)]
        if OPENSSL:
            ca, chain, key = tls_fixture(self.root / 'upgrade certs')
            tls = trust_local(ca)
            tls.set_alpn_protocols(['http/1.1'])
            modes.append(('tls', (chain, key), tls))

        offers = b'Connection: Keep-Alive, UpGrAdE\r\nUpgrade: ignored\r\nUpgrade: , PaCkEt/One\r\n'

        @contextlib.contextmanager
        def peer(port, tls):
            with socket.create_connection(('127.0.0.1', port), timeout=5) as raw:
                if tls:
                    with tls.wrap_socket(raw, server_hostname='localhost') as secured:
                        yield secured
                else:
                    yield raw

        def request(target, head=offers, version=b'HTTP/1.1', method=b'GET'):
            return method + b' ' + target + b' ' + version + b'\r\nHost: localhost\r\n' + head + b'\r\n'

        def read_switch(stream, application_header=b''):
            self.assertEqual(stream.readline(), b'HTTP/1.1 101 Switching Protocols\r\n')
            self.assertEqual(stream.readline(), b'Connection: Upgrade\r\n')
            self.assertEqual(stream.readline(), b'Upgrade: packet/One\r\n')
            if application_header:
                self.assertEqual(stream.readline(), application_header)
            self.assertEqual(stream.readline(), b'\r\n')

        for profile, app in self.profiles(package):
            for mode, arguments, tls in modes:
                with self.subTest(profile=profile, transport=mode), server(app, mode, *arguments) as (port, _, output):
                    before, after = b'\x00\xffone', b'two\xff\x00'
                    with peer(port, tls) as connection, connection.makefile('rb') as stream:
                        connection.sendall(request(b'/duplex', offers + b'Content-Length: 0\r\n') + before)
                        read_switch(stream, b'X-Protocol-Info: kept\r\n')
                        self.assertEqual(stream.read(len(before)), before)
                        connection.sendall(after)
                        self.assertEqual(stream.read(len(after)), after)

                    for wire, status, body in (
                        (request(b'/decline'), 200, b'still HTTP'),
                        (request(b'/duplex', version=b'HTTP/1.0'), 400, b'protocol not offered'),
                        (request(b'/duplex', b'Upgrade: packet/One\r\nConnection: close\r\n'), 400, b'protocol not offered'),
                        (request(b'/duplex', b'Connection: Upgrade\r\n'), 400, b'protocol not offered'),
                        (request(b'/duplex', b'Connection: Upgrade\r\nUpgrade: packet/One/Extra\r\n'), 400, b''),
                        (request(b'/duplex', b'Connection: Up grade\r\nUpgrade: packet/One\r\n'), 400, b''),
                        (request(b'/duplex', offers + b'Content-Length: 1\r\n'), 400, b''),
                        (request(b'/duplex', offers + b'Transfer-Encoding: chunked\r\n'), 400, b''),
                        (request(b'localhost:80', b'', method=b'CONNECT'), 400, b''),
                        (request(b'/unoffered'), 500, b'internal server error'),
                        (request(b'/reserved'), 500, b'internal server error'),
                    ):
                        with self.subTest(wire=wire), peer(port, tls) as connection:
                            connection.sendall(wire)
                            with contextlib.closing(http.client.HTTPResponse(connection)) as response:
                                response.begin()
                                self.assertEqual((response.status, response.read()), (status, body))
                    with peer(port, tls) as connection:
                        connection.sendall(request(b'/cancel'))
                        with connection.makefile('rb') as stream:
                            read_switch(stream)
                            self.assertEqual(output.line(), b'upgrade entered\n')
                        reset_on_close(connection)
                    self.assertEqual(output.line(), b'upgrade cancelled\n')
                    with peer(port, tls) as connection:
                        connection.sendall(request(b'/ready', b'Connection: close\r\n'))
                        with contextlib.closing(http.client.HTTPResponse(connection)) as response:
                            response.begin()
                            self.assertEqual((response.status, response.read()), (200, b'ready'))

    def test_websocket_handshake_and_masked_frames_on_upgraded_transport(self):
        package = self.root / 'websocket'
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text('{"name":"test/websocket-wire","version":"1.0.0"}')
        (package / 'src/main.ly').write_text(HTTP_HELPERS + '''
import std.http.{Request, Router}
import std.websocket.{WebSocket, WebSocketOpcode, acceptWebSocket}

async fn echo(socket: WebSocket): Unit {
    val data = (await socket.readFrame()).unwrap().unwrap()
    #assert(data.opcode == WebSocketOpcode.Binary && data.final)
    (await socket.writeFrame(data)).unwrap()
    val closing = (await socket.readFrame()).unwrap().unwrap()
    #assert(closing.opcode == WebSocketOpcode.Close && closing.final)
    (await socket.writeFrame(closing)).unwrap()
}

async fn main(): Unit {
    val router = Router()
    router.get("/ws", async (request: Request): Response => {
        match acceptWebSocket(request, echo, subprotocol: Some("binary-echo")) {
            Ok(response) => response,
            Err(_) => Response.text(400, "handshake refused"),
        }
    })
    val listener = requireHttp(listen(0))
    print(listener.port())
    await router.serve(listener)
}
''', encoding='utf-8')

        def request(version):
            return (b'GET /ws HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: WebSocket\r\n'
                    b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: ' + version +
                    b'\r\nSec-WebSocket-Protocol: chat, binary-echo\r\n\r\n')

        def masked(opcode, payload):
            key = b'\x18\xc7\x6a\x51'
            return bytes([0x80 | opcode, 0x80 | len(payload)]) + key + bytes(byte ^ key[index % len(key)] for index, byte in enumerate(payload))

        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, _, _):
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection, connection.makefile('rb') as stream:
                    data = b'\x00\xffabc'
                    connection.sendall(request(b'13') + masked(2, data))
                    self.assertEqual(stream.readline(), b'HTTP/1.1 101 Switching Protocols\r\n')
                    fields = http.client.parse_headers(stream)
                    self.assertEqual(fields['Upgrade'], 'websocket')
                    self.assertEqual(fields['Sec-WebSocket-Accept'], 's3pPLMBiTxaQ9kYGzzhZRbK+xOo=')
                    self.assertEqual(fields['Sec-WebSocket-Protocol'], 'binary-echo')
                    self.assertEqual(stream.read(2 + len(data)), bytes([0x82, len(data)]) + data)
                    closing = b'\x03\xe8done'
                    connection.sendall(masked(8, closing))
                    self.assertEqual(stream.read(2 + len(closing)), bytes([0x88, len(closing)]) + closing)
                with socket.create_connection(('127.0.0.1', port), timeout=5) as connection:
                    connection.sendall(request(b'12'))
                    with contextlib.closing(http.client.HTTPResponse(connection)) as response:
                        response.begin()
                        self.assertEqual((response.status, response.read()), (400, b'handshake refused'))

    def test_cancel_disconnect_wait_without_closing_connection(self):
        package = self.root / "wait-disconnect"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http-wait-disconnect","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + '''
import std.http.{Request}
import std.io.{readLine}

async fn waitForPeer(request: Request): Bool {
    print("waiting")
    await request.waitDisconnect(20000)
}

async fn main(): Unit {
    val listener = requireHttp(listen(0))
    defer listener.close()
    print(listener.port())
    requireHttp(await listener.withAccepted<Unit>(5000, async (request: Request) => {
        val waiting = spawn waitForPeer(request)
        await parallel { #assert(match readLine() { Ok(Some(line)) => line == "cancel", _ => false }, "cancel gate") }
        waiting.cancel()
        val cancelled = awaitOutcome(waiting)
        #assert(match cancelled { Cancelled(_) => true, _ => false })
        val localClose = spawn request.waitDisconnect()
        requireHttp(await request.respond(Response.text(200, "still connected")))
        val lost = await localClose
        #assert(!lost && !request.disconnected(), "local response close looked like a peer disconnect")
        await parallel { #assert(match readLine() { Ok(Some(line)) => line == "closed", _ => false }, "close gate") }
        #assert(!Task.cancelled(), "local response close cancelled its own handler")
        print("finished")
    }))
}
''', encoding="utf-8")
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, output):
                with socket.create_connection(("127.0.0.1", port), timeout=5) as connection:
                    connection.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
                    self.assertEqual(output.line(), b"waiting\n")
                    process.stdin.write(b"cancel\n")
                    process.stdin.flush()
                    response = http.client.HTTPResponse(connection)
                    response.begin()
                    self.assertEqual((response.status, response.read()), (200, b"still connected"))
                    self.assertEqual(connection.recv(1), b"")
                    process.stdin.write(b"closed\n")
                    process.stdin.flush()
                    self.assertEqual(output.line(), b"finished\n")
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())

    def test_disconnect_and_framing(self):
        package = self.root / "listener"
        (package / "src").mkdir(parents=True)
        (package / "lyra.json").write_text('{"name":"test/http","version":"1.0.0"}')
        (package / "src/main.ly").write_text(HTTP_HELPERS + r'''
import std.http.{Listener}
import std.io.{readLine}

async fn expectRejection(server: Listener, kind: HttpErrorKind): Unit {
    val pending = spawn server.accept(5000)
    val probe = await server.accept(0)
    #assert(failed(probe, HttpErrorKind.Busy), "manual receiver was not registered")
    print("send invalid request")
    val rejected = await pending
    #assert(failed(rejected, kind), "wrong rejection kind")
}

async fn main(): Unit {
    val server = requireHttp(listen(0, options: HttpServerOptions(capacity: 1)))
    print(server.port())
    val first = requireHttp(await server.accept(5000))
    print(first.method())
    await blocking { val _ = readLine() }
    val lost = await first.waitDisconnect(5000)
    #assert(lost && first.disconnected(), "client still connected")
    await first.closeAndWait()
    val second = requireHttp(await server.accept(5000))
    #assert(second.headerValues("x-binary")[0] == b"\xff")
    #assert(failed(second.header("x-binary"), HttpErrorKind.InvalidUtf8))
    val headers = second.headers("X-Test")
    #assert(headers.size == 3 && headers[0] == "one" && headers[1] == "two" && headers[2] == "", "header order, case and empty value")
    #assert(failed(second.header("x-test"), HttpErrorKind.DuplicateHeader), "a repeated header is not single-valued")
    #assert(requireHttp(second.header("absent")) == None && requireHttp(second.header("HOST")) == Some("localhost"), "absent and unique header")
    #assert(match requireHttp(second.header("x-long")) { Some(value) => value.size == 8500, None => false }, "fragmented header")
    #assert(second.cookie("session") == Some("x=y") && second.cookie("blank") == Some(""), "cookies in repeated fields")
    #assert(second.cookie("Session") == None && second.cookie("unknown") == None, "cookie names are case-sensitive")
    #assert(failed(second.text(), HttpErrorKind.InvalidUtf8), "byte body does not silently become text")
    val response = Response.bytes(200, "application/octet-stream", second.body()).withHeader("X-Echo", "present")
    val badLength = await second.respond(response.withHeader("content-length", "999"))
    val badHeader = await second.respond(response.withHeader("X-Bad", "value\r\nX-Fake: value"))
    #assert(failed(badLength, HttpErrorKind.Invalid), "managed framing")
    #assert(failed(badHeader, HttpErrorKind.Invalid), "invalid header")
    requireHttp(await second.respond(response))
    val after = await second.respond(response)
    #assert(failed(after, HttpErrorKind.Closed), "write after close")
    await expectRejection(server, HttpErrorKind.Malformed)
    await expectRejection(server, HttpErrorKind.TooLarge)
    await expectRejection(server, HttpErrorKind.TooLarge)
    for attempt in 0..<3 {
        await expectRejection(server, HttpErrorKind.Malformed)
    }
    await expectRejection(server, HttpErrorKind.UnsupportedExpectation)
    await server.closeAndWait()
    val closed = await server.accept(5000)
    #assert(failed(closed, HttpErrorKind.Closed), "accept after close")
}
''')
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, output):
                with socket.create_connection(("127.0.0.1", port), 5) as drop:
                    drop.sendall(b"GET /hold HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    self.assertEqual(output.line(), b"GET\n")
                    reset_on_close(drop)
                process.stdin.write(b"continue\n")
                process.stdin.flush()
                with socket.create_connection(("127.0.0.1", port), 5) as echo:
                    echo.sendall(b"POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n"
                                 b"X-TEST: one\t \r\nx-test: two\r\nX-Test:\r\nX-Binary: \xff\r\n"
                                 b'Cookie: other=1; session="x=y"\r\ncOOkie: blank=\r\nX-Long: ' + b"z" * 8500 + b"\r\n\r\n")
                    echo.sendall(b"2\r\nA\x00\r\n2\r\n\xffC\r\n0\r\nX-Test: trailer\r\n\r\n")
                    answer = http.client.HTTPResponse(echo)
                    answer.begin()
                    self.assertEqual((answer.status, answer.getheader("X-Echo"), answer.read()), (200, "present", b"A\x00\xffC"))
                for raw, expected in (
                    (b"not a request\r\n\r\n", 400),
                    (b"GET /" + b"a" * 9000 + b" HTTP/1.1\r\nHost: x\r\n\r\n", 413),
                    (b"GET / HTTP/1.1\r\nHost: x\r\nX-Large: " + b"a" * 32768 + b"\r\n\r\n", 413),
                    (b"GET / HTTP/1.1\r\n\r\n", 400),
                    (b"GET / HTTP/1.1\r\nHost: x\r\nhost: x\r\n\r\n", 400),
                    (b"GET / HTTP/1.1\r\nHost: user@localhost\r\n\r\n", 400),
                    (b"POST / HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\nContent-Length: 4\r\n\r\n", 417),
                ):
                    self.assertEqual(output.line(), b"send invalid request\n")
                    with socket.create_connection(("127.0.0.1", port), 5) as sock:
                        sock.settimeout(2)
                        sock.sendall(raw)
                        with contextlib.closing(http.client.HTTPResponse(sock)) as response:
                            response.begin()
                            self.assertEqual((response.status, response.read()), (expected, b""))
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())

    def test_disconnect_cancels_owner_before_blocking_worker_finishes(self):
        package = self.root / 'async-listener'
        shutil.copytree(CANCELLATION, package, ignore=shutil.ignore_patterns('build', 'lyra.lock'))
        for profile, app in self.profiles(package):
            with self.subTest(profile=profile), server(app) as (port, process, output):
                with socket.create_connection(('127.0.0.1', port), timeout=5) as drop:
                    drop.sendall(b'GET /hold HTTP/1.1\r\nHost: localhost\r\n\r\n')
                    self.assertEqual(output.line(), b'worker waiting\n')
                    reset_on_close(drop)
                self.assertEqual(output.line(), b'cancellation observed\n')
                self.assertIsNone(process.poll())
                process.stdin.write(b'continue\n')
                process.stdin.flush()
                self.assertEqual(exchange(port, 'GET', '/next'), (200, 'text/plain', b'ready'))
                self.assertEqual(process.wait(timeout=5), 0)
                self.assertEqual(output.remaining(), b'worker released\nresource closed\nrequest closed\nrequest group closed\n')
                self.assertEqual(process.stderr.read(), b'')


if __name__ == "__main__":
    unittest.main()
