import contextlib
import http.server
import os
from pathlib import Path
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import unittest

from platform_cli import executable, running


COMPILER = Path(sys.argv.pop(1)).resolve()
OPENSSL = os.environ.get('LYRA_TEST_OPENSSL') or shutil.which('openssl')


class FixtureHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def setup(self):
        super().setup()
        with self.server.lock:
            self.server.connections += 1
            self.connection_id = self.server.connections

    def log_message(self, *arguments):
        pass

    def handle(self):
        try:
            super().handle()
        except (ConnectionError, ssl.SSLEOFError, ssl.SSLZeroReturnError):
            self.close_connection = True

    def reply(self, status, content=b'', headers=()):
        try:
            self.send_response_only(status)
            self.send_header('Content-Length', str(len(content)))
            for name, value in headers:
                self.send_header(name, value)
            self.end_headers()
            if self.command != 'HEAD':
                self.wfile.write(content)
        except (ConnectionError, ssl.SSLEOFError, ssl.SSLZeroReturnError):
            self.close_connection = True

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        if self.path == '/data':
            self.reply(200, b'xy\x00\xff', [('Set-Cookie', 'one=1'), ('set-cookie', 'two=2'), ('X-Raw', '\xff')])
        elif self.path == '/trailers':
            self.send_response_only(200)
            self.send_header('Transfer-Encoding', 'chunked')
            self.send_header('Content-Type', 'text/plain')
            self.send_header('Trailer', 'X-Checksum')
            self.end_headers()
            self.wfile.write(b'3\r\nabc\r\n0\r\nX-Checksum: one\r\nx-checksum: two\r\nContent-Type: invalid\r\n\r\n')
        elif self.path == '/redirect':
            self.reply(302, headers=[('Location', '/data')])
        elif self.path == '/redirect-elsewhere':
            self.reply(302, headers=[('Location', 'http://127.0.0.1:1/secret')])
        elif self.path == '/redirect-ambiguous':
            self.reply(302, headers=[('Location', '/data'), ('lOcAtIoN', '/elsewhere')])
        elif self.path == '/redirect-loop':
            self.reply(302, headers=[('Location', '/redirect-loop')])
        elif self.path == '/budget-start':
            self.reply(302, b'a' * 64, [('Location', '/budget-end')])
        elif self.path == '/budget-end':
            self.reply(200, b'b' * 96)
        elif self.path == '/large':
            self.reply(200, b'z' * 32768)
        elif self.path == '/large-header':
            self.reply(200, headers=[('X-Large', 'x' * 256)])
        elif self.path in ('/stream-gated', '/stream-wait'):
            prefix = b'first' if self.path == '/stream-gated' else b''
            self.send_response_only(201)
            self.send_header('Content-Length', str(len(prefix) + 32768))
            self.send_header('X-Stream', 'yes')
            self.end_headers()
            self.wfile.write(prefix)
            self.wfile.flush()
            self.server.pending = self.connection
            self.server.arrived.set()
            self.server.release.wait(timeout=30)
            try:
                self.wfile.write(b'z' * 32768)
            except (ConnectionError, ssl.SSLError):
                self.close_connection = True
        elif self.path == '/stream-large':
            self.reply(200, b'z' * (10 * 1024 * 1024))
        elif self.path == '/slow':
            self.server.pending = self.connection
            self.server.arrived.set()
            self.server.release.wait(timeout=30)
            self.reply(200, b'too late')
        elif self.path == '/ok':
            self.reply(200, b'ok')
        elif self.path == '/reuse':
            self.reply(200, str(self.connection_id).encode('ascii'))
        elif self.path == 'http://proxy-target.invalid/from/../through%2Fhere?':
            self.reply(200, b'explicit proxy')
        else:
            self.reply(404, b'not found')

    def do_PUT(self):
        content = self.rfile.read(int(self.headers.get('Content-Length', '0')))
        self.reply(201, content, [('X-Echo', self.headers['X-Echo'])])

    def do_POST(self):
        if self.path == '/trailer-rejected':
            self.close_connection = True
            self.reply(413, b'rejected', [('Connection', 'close')])
            return
        if self.path == '/trailer-legacy':
            self.close_connection = True
            self.protocol_version = 'HTTP/1.0'
            self.reply(505)
            return
        if self.path not in self.server.upload_ended:
            self.reply(404)
            return
        body = bytearray()
        fields = []
        try:
            while size_line := self.rfile.readline():
                size = int(size_line, 16)
                if size == 0:
                    while field := self.rfile.readline():
                        if field == b'\r\n':
                            self.server.uploaded[self.path] = (dict(self.headers), bytes(body), fields)
                            self.reply(201, b'uploaded')
                            return
                        fields.append(field)
                    break
                body.extend(self.rfile.read(size))
                if self.rfile.read(2) != b'\r\n':
                    break
        finally:
            self.server.upload_ended[self.path].set()


class FixtureServer(http.server.ThreadingHTTPServer):
    # Keep the fixture's accept queue from limiting the concurrent requests under test.
    request_queue_size = socket.SOMAXCONN


@contextlib.contextmanager
def server(tls=None):
    with FixtureServer(('127.0.0.1', 0), FixtureHandler) as fixture:
        if tls:
            fixture.socket = tls.wrap_socket(fixture.socket, server_side=True)
        fixture.arrived = threading.Event()
        fixture.release = threading.Event()
        fixture.lock = threading.Lock()
        fixture.connections = 0
        fixture.uploaded = {}
        fixture.upload_ended = {path: threading.Event() for path in (
            '/upload', '/trailer-only', '/invalid-trailer', '/undeclared-trailer', '/writer-error', '/cancelled-upload',
        )}
        thread = threading.Thread(target=fixture.serve_forever, kwargs={'poll_interval': 0.05}, daemon=True)
        thread.start()
        try:
            yield fixture
        finally:
            fixture.release.set()
            fixture.shutdown()
            thread.join()


class HttpClient(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / 'src').mkdir()
        (self.root / 'lyra.json').write_text('{"name":"test/http-client","version":"0.1.0"}', encoding='utf-8')

    def programs(self, source):
        (self.root / 'src/main.ly').write_text(source, encoding='utf-8')
        for mode, flags in (('debug', []), ('release', ['--release'])):
            app = executable(self.root / mode)
            build = subprocess.run([COMPILER, 'build', self.root, *flags, '-o', app], capture_output=True, timeout=45)
            with self.subTest(mode=mode):
                self.assertEqual(build.returncode, 0, build.stderr.decode())
            if build.returncode == 0:
                yield app

    def test_binary_headers_requests_redirects_proxy_and_limits(self):
        for app in self.programs(r'''
import std.http.{ClientResponse}
import std.http.{HttpClientError}
import std.http.{HttpClientOptions}
import std.http.{Header}
import std.http.{httpGet}
import std.http.{httpRequest}
import std.os.{args}

fn require(result: Result<ClientResponse, HttpClientError>): ClientResponse {
    match result { Ok(response) => response, Err(problem) => throw Exception(problem.message()) }
}

fn show(result: Result<ClientResponse, HttpClientError>): Unit {
    match result {
        Ok(response) => print(response.status),
        Err(error) => print(match error.kind {
            InvalidRequest => "invalid", TimedOut => "timeout", TooLarge => "large", TooManyRedirects => "limit",
            RedirectRejected => "redirect rejected", Network => "network", _ => error.message(),
        }),
    }
}

async fn main(): Unit {
    val base = match args() { Ok(value) => value[0], Err(problem) => throw Exception(problem.message()) }
    val binary = require(await httpGet(base + "/data"))
    print(binary.text() == None && binary.body.size == 4 && binary.body[2] == 0 && binary.body[3] == 255)
    for value in binary.headerValues("sEt-CooKIE") { print(value.toString() ?? "invalid") }
    print(match binary.header("x-raw") { Some(value) => value.size == 1 && value[0] == 255, None => false })
    val notFound = require(await httpGet(base + "/missing"))
    print("${notFound.status}: ${notFound.text() ?? ""}")
    val payload = "A\0🙂".toBytes()
    val sent = require(await httpRequest("PUT", base + "/put", headers: [Header.text("x-echo", "token")], body: Some(payload)))
    print(sent.status == 201 && sent.body == payload)
    print(match sent.header("X-Echo") { Some(value) => value.toString() == Some("token"), None => false })
    show(await httpGet(base + "/redirect"))
    val follow = HttpClientOptions(maxRedirects: 1)
    show(await httpGet(base + "/redirect", follow))
    val head = require(await httpRequest("HEAD", base + "/redirect", options: follow))
    print(head.status == 200 && head.body.size == 0)
    show(await httpGet(base + "/redirect-elsewhere", follow))
    show(await httpGet(base + "/redirect-ambiguous", follow))
    show(await httpGet(base + "/redirect-loop", follow))
    show(await httpGet(base + "/large", HttpClientOptions(maxResponseBytes: 1024)))
    show(await httpGet(base + "/large-header", HttpClientOptions(maxResponseBytes: 128)))
    show(await httpGet(base + "/budget-start", HttpClientOptions(maxRedirects: 1, maxResponseBytes: 160)))
    show(await httpGet(base + "/slow", HttpClientOptions(timeoutMs: 150)))
    show(await httpGet("file:///not-a-network-resource"))
    show(await httpRequest("GET", base + "/data", headers: [Header.text("X-Bad", "a\r\nb")] ))
    show(await httpGet(base + "/data", HttpClientOptions(maxResponseBytes: 0)))
    val proxied = require(await httpGet("http://proxy-target.invalid/from/../through%2Fhere?", HttpClientOptions(proxy: Some(base))))
    print(proxied.text() ?? "invalid")
}
'''):
            with self.subTest(mode=app.stem), server() as fixture:
                direct = subprocess.run([app, f'http://127.0.0.1:{fixture.server_port}'], capture_output=True, timeout=15,
                                        env={**os.environ, 'http_proxy': 'http://127.0.0.1:1', 'NO_PROXY': '*'})
                self.assertEqual(direct.returncode, 0, direct.stderr.decode())
                self.assertEqual(direct.stderr, b'')
                self.assertEqual(direct.stdout, b'true\none=1\ntwo=2\ntrue\n404: not found\ntrue\ntrue\n302\n200\ntrue\n'
                                 b'redirect rejected\nnetwork\nlimit\nlarge\nlarge\nlarge\ntimeout\ninvalid\ninvalid\ninvalid\nexplicit proxy\n')
                self.assertTrue(fixture.arrived.is_set())

    def test_response_trailers_are_available_only_after_eof(self):
        for app in self.programs(r'''
import std.http.{ClientStream, Header, HttpClientError, httpGet, withHttpResponse}
import std.os.{args}

fn check(trailers: FrozenList<Header>): Unit {
    #assert(trailers.size == 2 && trailers[0].matches("X-Checksum") && trailers[1].matches("X-Checksum"))
    #assert(trailers[0].value == b"one" && trailers[1].value == b"two")
}

async fn main(): Result<Unit, Error> {
    val url = (args()?)[0] + "/trailers"
    val completed = await httpGet(url)?
    #assert(completed.body == b"abc" && completed.header("X-Checksum") == None)
    #assert(completed.header("Content-Type") == Some(b"text/plain"))
    check(completed.trailers)
    await withHttpResponse<Unit>("GET", url, async (stream: ClientStream): Result<Unit, HttpClientError> => {
        #assert(stream.trailers() == None)
        var content = b""
        while true {
            match (await stream.read())? {
                Some(chunk) => { content += chunk },
                None => break,
            }
        }
        #assert(content == b"abc" && stream.header("X-Checksum") == None)
        check(stream.trailers().unwrap())
        Ok({})
    })?
    await withHttpResponse<Unit>("GET", url, async (stream: ClientStream): Result<Unit, HttpClientError> => {
        #assert((await stream.read())? == Some(b"abc"))
        #assert(stream.trailers() == None)
        Ok({})
    })?
    Ok({})
}
'''):
            with self.subTest(mode=app.stem), server() as fixture:
                result = subprocess.run([app, f'http://127.0.0.1:{fixture.server_port}'], capture_output=True, timeout=15)
                self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_request_trailers_follow_the_body_and_failures_abort_upload(self):
        for app in self.programs(r'''
import std.http.{ClientRequest, Header, HttpClientError, HttpClientErrorKind, httpRequest}
import std.io.{AsyncWriter, ByteBuffer, ByteView, TransferFailure, writeAllAsync}
import std.os.{args}
import std.url.{Url}

async fn unused(writer: dyn AsyncWriter): Result<FrozenList<Header>, TransferFailure> {
    throw Exception("invalid request started its producer")
}

fn invalid(result: Result<ClientRequest, HttpClientError>): Bool {
    match result { Err(error) => error.kind == HttpClientErrorKind.InvalidRequest, _ => false }
}

async fn main(): Result<Unit, Error> {
    val base = (args()?)[0]
    val target = Url.parse(base + "/upload")?
    val names = FrozenList(["X-Checksum", "X-Empty"])
    #assert(invalid(ClientRequest.streamWithTrailers("GET", target, names, unused)))
    #assert(invalid(ClientRequest.streamWithTrailers("POST", target, FrozenList(["Content-Length"]), unused)))
    #assert(invalid(ClientRequest.streamWithTrailers("POST", target, FrozenList(["Bad Name"]), unused)))
    #assert(invalid(ClientRequest.streamWithTrailers("POST", target, FrozenList(["X-Checksum", "x-CHECKSUM"]), unused)))
    #assert(invalid(ClientRequest.streamWithTrailers("POST", target, names, unused, headers: FrozenList([Header.text("Trailer", "X-Other")]))))

    val request = ClientRequest.streamWithTrailers("POST", target, names,
        async (writer: dyn AsyncWriter): Result<FrozenList<Header>, TransferFailure> => {
            val payload = ByteBuffer(40000)
            payload.writable().fill(0xab).unwrap()
            await writeAllAsync(writer, ByteView.of(b"a\x00b"))?
            await writeAllAsync(writer, payload.view())?
            Ok(FrozenList([Header.text("X-Checksum", "first"), Header("x-checksum", b"\xff"), Header.text("X-Empty", "")]))
        })?
    val received = await httpRequest(request)?
    #assert(received.status == 201 && received.body == b"uploaded")

    val only = ClientRequest.streamWithTrailers("POST", Url.parse(base + "/trailer-only")?, FrozenList(["X-Checksum"]),
        async (writer: dyn AsyncWriter): Result<FrozenList<Header>, TransferFailure> => {
            Ok(FrozenList([Header.text("X-Checksum", "empty body")]))
        })?
    #assert((await httpRequest(only)?).status == 201)

    val invalidPaths = ["/invalid-trailer", "/undeclared-trailer"]
    val invalidFields = [Header.text("X-Checksum", "before\r\nafter"), Header.text("X-Other", "valid")]
    for index in 0..<invalidPaths.size {
        val field = invalidFields[index]
        val malformed = ClientRequest.streamWithTrailers("POST", Url.parse(base + invalidPaths[index])?, names,
            async (writer: dyn AsyncWriter): Result<FrozenList<Header>, TransferFailure> => {
                await writeAllAsync(writer, ByteView.of(b"prefix"))?
                Ok(FrozenList([field]))
            })?
        #assert(match await httpRequest(malformed) { Err(error) => error.kind == HttpClientErrorKind.InvalidRequest, _ => false })
    }

    val failed = ClientRequest.streamWithTrailers("POST", Url.parse(base + "/writer-error")?, names,
        async (writer: dyn AsyncWriter): Result<FrozenList<Header>, TransferFailure> => {
            await writeAllAsync(writer, ByteView.of(b"prefix"))?
            Err(TransferFailure(6, Error("producer refused")))
        })?
    #assert(match await httpRequest(failed) {
        Err(error) => error.kind == HttpClientErrorKind.Body && error.transfer.unwrap().count == 6 && error.cause.unwrap().message == "producer refused",
        _ => false,
    })

    val park = Channel<Unit>(0)
    val started = Channel<Unit>(1)
    var producerCancelled = false
    val cancel = ClientRequest.streamWithTrailers("POST", Url.parse(base + "/cancelled-upload")?, names,
        async (writer: dyn AsyncWriter): Result<FrozenList<Header>, TransferFailure> => {
            defer { producerCancelled = Task.cancelled() }
            await writeAllAsync(writer, ByteView.of(b"prefix"))?
            await started.send({})
            val _ = await park.receive()
            Ok(FrozenList([Header.text("X-Checksum", "unreachable")]))
        })?
    val ongoing = spawn httpRequest(cancel)
    val _ = await started.receive()
    ongoing.cancel()
    #assert(match awaitOutcome(ongoing) { Cancelled(_) => producerCancelled, _ => false })

    val reject = ClientRequest.streamWithTrailers("POST", Url.parse(base + "/trailer-rejected")?, names,
        async (writer: dyn AsyncWriter): Result<FrozenList<Header>, TransferFailure> => {
            val _ = await park.receive()
            Ok(FrozenList<Header>([]))
        })?
    val rejected = await httpRequest(reject)?
    #assert(rejected.status == 413 && rejected.body == b"rejected")

    val legacy = ClientRequest.streamWithTrailers("POST", Url.parse(base + "/trailer-legacy")?, names,
        async (writer: dyn AsyncWriter): Result<FrozenList<Header>, TransferFailure> => {
            Ok(FrozenList([Header.text("X-Checksum", "value")]))
        })?
    #assert(match await httpRequest(legacy) { Err(error) => error.kind == HttpClientErrorKind.Unsupported, _ => false })
    Ok({})
}
'''):
            with self.subTest(mode=app.stem), server() as fixture:
                result = subprocess.run([app, f'http://127.0.0.1:{fixture.server_port}'], capture_output=True, timeout=15)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                for path in ('/writer-error', '/invalid-trailer', '/undeclared-trailer', '/cancelled-upload'):
                    self.assertTrue(fixture.upload_ended[path].wait(timeout=3), path)
                    self.assertNotIn(path, fixture.uploaded)
                headers, body, fields = fixture.uploaded['/upload']
                self.assertEqual(headers['Trailer'], 'X-Checksum, X-Empty')
                self.assertEqual(headers['Transfer-Encoding'], 'chunked')
                self.assertNotIn('X-Checksum', headers)
                self.assertEqual(body, b'a\x00b' + b'\xab' * 40000)
                self.assertEqual(fields, [b'X-Checksum: first\r\n', b'x-checksum: \xff\r\n', b'X-Empty: \r\n'])
                self.assertEqual(fixture.uploaded['/trailer-only'][1:], (b'', [b'X-Checksum: empty body\r\n']))

    @unittest.skipUnless(OPENSSL, 'local OpenSSL command is needed to generate an isolated test certificate')
    def test_https_validates_trust_and_hostname(self):
        certificate = self.root / 'server.pem'
        key = self.root / 'key.pem'
        config = self.root / 'openssl.cnf'
        config.write_text('''[req]
prompt = no
distinguished_name = dn
x509_extensions = extensions
[dn]
CN = localhost
[extensions]
basicConstraints = critical,CA:true
keyUsage = critical,digitalSignature,keyEncipherment,keyCertSign
subjectAltName = DNS:localhost
''', encoding='ascii')
        generate = subprocess.run([OPENSSL, 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-config', config.name,
                                   '-keyout', key.name, '-out', certificate.name], cwd=self.root, capture_output=True, timeout=15)
        self.assertEqual(generate.returncode, 0, generate.stderr.decode())
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(certificate, key)
        for app in self.programs('''
import std.http.{ClientResponse}
import std.http.{HttpClientError}
import std.http.{HttpClientOptions}
import std.http.{httpGet}
import std.http.{ClientStream, withHttpResponse}
import std.io.{readBytes}
import std.os.{args}

fn show(result: Result<ClientResponse, HttpClientError>): Unit {
    match result {
        Ok(response) => print(response.text() ?? "unexpected bytes"),
        Err(error) => print(error.message()),
    }
}

async fn main(): Unit {
    val values = match args() { Ok(value) => value, Err(problem) => throw Exception(problem.message()) }
    val certificate = match readBytes(values[2]) { Ok(value) => value, Err(problem) => throw Exception(problem.message()) }
    show(await httpGet(values[0]))
    val options = HttpClientOptions(caPem: Some(certificate))
    show(await httpGet(values[0], options))
    show(await httpGet(values[1], options))
    val streamed = await withHttpResponse("GET", values[0], async (response: ClientStream): Result<Int, HttpClientError> => {
        var size = 0
        while true {
            match (await response.read())? { Some(chunk) => { size += chunk.size }, None => break }
        }
        Ok(size)
    }, options: options)
    #assert(match streamed { Ok(value) => value == 2, Err(_) => false })
}
'''):
            with self.subTest(mode=app.stem), server(tls) as fixture:
                port = fixture.server_port
                result = subprocess.run([app, f'https://localhost:{port}/ok', f'https://127.0.0.1:{port}/ok', certificate],
                                        capture_output=True, timeout=15)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                failure = b'HTTP TLS connection or certificate verification failed\n'
                self.assertEqual((result.stdout, result.stderr), (failure + b'ok\n' + failure, b''))

    def test_cancel_waits_for_native_transfer_to_close(self):
        for app in self.programs('''
import std.http.{HttpClientOptions}
import std.http.{httpGet}
import std.io.{readLine}
import std.os.{args}

async fn main(): Unit {
    val base = match args() { Ok(value) => value[0], Err(problem) => throw Exception(problem.message()) }
    val pending = spawn httpGet(base + "/slow", HttpClientOptions(timeoutMs: 25000))
    val signal = await blocking { readLine() }
    match signal { Ok(Some("cancel")) => {}, _ => throw Exception("expected cancellation signal") }
    pending.cancel()
    match awaitOutcome(pending) {
        Cancelled(_) => print("cancelled"),
        _ => throw Exception("expected cancellation"),
    }
    match await httpGet(base + "/ok") {
        Ok(response) => print(response.text() ?? "invalid"),
        Err(problem) => throw Exception(problem.message()),
    }
}
'''):
            with self.subTest(mode=app.stem), server() as fixture:
                with running([app, f'http://127.0.0.1:{fixture.server_port}'], env={**os.environ, 'UV_THREADPOOL_SIZE': '2'}) as (process, output):
                    self.assertTrue(fixture.arrived.wait(timeout=8), 'native transfer did not reach the server')
                    process.stdin.write(b'cancel\n')
                    process.stdin.flush()
                    self.assertEqual(output.line(timeout=4), b'cancelled\n')
                    fixture.pending.settimeout(4)
                    try:
                        closing = fixture.pending.recv(1)
                    except ConnectionError:
                        closing = b''
                    self.assertEqual(closing, b'')
                    self.assertEqual(output.line(timeout=4), b'ok\n')
                    self.assertEqual(process.wait(timeout=4), 0)
                    self.assertEqual(process.stderr.read(), b'')

    def test_transfers_reuse_connections_while_native_workers_are_occupied(self):
        for app in self.programs('''
import std.http.{HttpClientErrorKind}
import std.http.{HttpClientOptions}
import std.http.{httpGet}
import std.io.{readLine}
import std.os.{args}
import std.sync.{AtomicInt}

async fn main(): Unit {
    val entered = AtomicInt()
    val parked = spawn blocking {
        entered.store(1)
        val _ = readLine()
    }
    while entered.load() == 0 { await sleepMs(1) }
    val url = match args() { Ok(values) => values[0], Err(error) => throw Exception(error.message()) }
    val first = match await httpGet(url + "/reuse") { Ok(value) => value, Err(error) => throw Exception(error.message()) }
    val second = match await httpGet(url + "/reuse") { Ok(value) => value, Err(error) => throw Exception(error.message()) }
    #assert(first.body == second.body)
    val result = await httpGet(url + "/slow", HttpClientOptions(timeoutMs: 150))
    #assert(match result { Err(error) => error.kind == HttpClientErrorKind.TimedOut, _ => false })
    print("reused and timed out")
    await parked
}
'''):
            with self.subTest(mode=app.stem), server() as fixture:
                with running([app, f'http://127.0.0.1:{fixture.server_port}'],
                             env={**os.environ, 'UV_THREADPOOL_SIZE': '1'}) as (process, output):
                    self.assertEqual(output.line(timeout=5), b'reused and timed out\n')
                    self.assertTrue(fixture.arrived.is_set())
                    self.assertEqual(fixture.connections, 1)
                    process.stdin.write(b'release\n')
                    process.stdin.flush()
                    self.assertEqual(process.wait(timeout=5), 0, process.stderr.read().decode())

    def test_request_capacity_is_bounded_and_cancellation_releases_it(self):
        for app in self.programs('''
import std.http.{HttpClientError, HttpClientErrorKind, HttpClientOptions, ClientResponse, httpGet}
import std.io.{readLine}
import std.os.{args}

async fn main(): Unit {
    val base = match args() { Ok(values) => values[0], Err(error) => throw Exception(error.message()) }
    val jobs: List<Task<Result<ClientResponse, HttpClientError>>> = []
    for index in 0..<129 { jobs.add(spawn httpGet(base + "/slow", HttpClientOptions(timeoutMs: 25000))) }
    #assert(match await jobs[128] { Err(error) => error.kind == HttpClientErrorKind.Busy, _ => false })
    print("capacity reached")
    val _ = await blocking { readLine() }
    for job in jobs { job.cancel() }
    for job in jobs { val _ = awaitOutcome(job) }
    print("joined cancelled jobs")
    match await httpGet(base + "/ok") {
        Ok(response) => print(response.text() ?? "invalid"),
        Err(error) => throw Exception(error.message()),
    }
}
'''):
            with self.subTest(mode=app.stem), server() as fixture:
                with running([app, f'http://127.0.0.1:{fixture.server_port}']) as (process, output):
                    self.assertEqual(output.line(timeout=8), b'capacity reached\n')
                    self.assertTrue(fixture.arrived.wait(timeout=5))
                    with fixture.lock:
                        self.assertLessEqual(fixture.connections, 16)
                    process.stdin.write(b'cancel\n')
                    process.stdin.flush()
                    self.assertEqual(output.line(timeout=5), b'joined cancelled jobs\n')
                    self.assertEqual(output.line(timeout=5), b'ok\n')
                    self.assertEqual(process.wait(timeout=5), 0, process.stderr.read().decode())

    def test_stream_reads_before_completion_and_reuses_the_connection(self):
        for app in self.programs('''
import std.http.{ClientStream, HttpClientError, HttpClientOptions, httpGet, withHttpResponse}
import std.os.{args}

async fn main(): Unit {
    val base = match args() { Ok(values) => values[0], Err(error) => throw Exception(error.message()) }
    val result = await withHttpResponse("GET", base + "/stream-gated", async (stream: ClientStream): Result<Int, HttpClientError> => {
        #assert(stream.status == 201)
        #assert(stream.header("x-stream") == Some("yes".toBytes()))
        val first = (await stream.read())?
        #assert(first == Some("first".toBytes()))
        print("received first chunk")
        var total = 5
        while true {
            match (await stream.read())? {
                Some(chunk) => { total += chunk.size },
                None => break,
            }
        }
        #assert((await stream.read())? == None)
        Ok(total)
    })
    #assert(match result { Ok(value) => value == 32773, Err(_) => false })
    val first = match await httpGet(base + "/reuse") { Ok(value) => value, Err(error) => throw Exception(error.message()) }
    #assert(first.text() == Some("1"))
    val large = await withHttpResponse("GET", base + "/stream-large", async (stream: ClientStream): Result<Int, HttpClientError> => {
        var total = 0
        var blocks = 0
        while true {
            match (await stream.read())? {
                Some(chunk) => {
                    #assert(chunk.size <= 16384)
                    total += chunk.size
                    blocks += 1
                    if blocks % 100 == 0 { await sleepMs(1) }
                },
                None => break,
            }
        }
        Ok(total)
    }, options: HttpClientOptions(maxResponseBytes: 12 * 1024 * 1024))
    #assert(match large { Ok(value) => value == 10 * 1024 * 1024, Err(_) => false })
    print("streamed and reused")
}
'''):
            with self.subTest(mode=app.stem), server() as fixture:
                with running([app, f'http://127.0.0.1:{fixture.server_port}']) as (process, output):
                    self.assertEqual(output.line(timeout=5), b'received first chunk\n')
                    self.assertTrue(fixture.arrived.is_set())
                    fixture.release.set()
                    self.assertEqual(output.line(timeout=10), b'streamed and reused\n')
                    self.assertEqual(process.wait(timeout=5), 0, process.stderr.read().decode())

    def test_stream_timeout_limit_early_exit_and_closed_handle(self):
        for app in self.programs('''
import std.http.{ClientStream, HttpClientError, HttpClientErrorKind, HttpClientOptions, httpGet, withHttpResponse}
import std.os.{args}

async fn main(): Unit {
    val base = match args() { Ok(values) => values[0], Err(error) => throw Exception(error.message()) }
    var saved: ClientStream? = None
    val result = await withHttpResponse("GET", base + "/stream-wait", async (stream: ClientStream): Result<Unit, HttpClientError> => {
        saved = Some(stream)
        print("received headers")
        await sleepMs(400)
        val pending = (await stream.read())?
        Ok({})
    }, options: HttpClientOptions(timeoutMs: 150))
    #assert(match result { Err(error) => error.kind == HttpClientErrorKind.TimedOut, _ => false })
    val previous = match saved { Some(value) => value, None => throw Exception("missing stream") }
    #assert(match await previous.read() { Err(error) => error.kind == HttpClientErrorKind.Closed, _ => false })
    await previous.close()
    val limited = await withHttpResponse("GET", base + "/large", async (stream: ClientStream): Result<Unit, HttpClientError> => {
        while true { if (await stream.read())? == None { break } }
        Ok({})
    }, options: HttpClientOptions(maxResponseBytes: 1024))
    #assert(match limited { Err(error) => error.kind == HttpClientErrorKind.TooLarge, _ => false })
    val paused = await withHttpResponse("GET", base + "/stream-large", async (stream: ClientStream): Result<Unit, HttpClientError> => {
        await sleepMs(400)
        while true { if (await stream.read())? == None { break } }
        Ok({})
    }, options: HttpClientOptions(timeoutMs: 150))
    #assert(match paused { Err(error) => error.kind == HttpClientErrorKind.TimedOut, _ => false })
    val closed = await withHttpResponse("GET", base + "/stream-wait", async (stream: ClientStream): Result<Unit, HttpClientError> => {
        val first = spawn stream.read()
        await sleepMs(0)
        #assert(match await stream.read() { Err(error) => error.kind == HttpClientErrorKind.Busy, _ => false })
        await stream.close()
        #assert(match await first { Err(error) => error.kind == HttpClientErrorKind.Closed, _ => false })
        Ok({})
    })
    #assert(match closed { Ok(_) => true, Err(_) => false })
    val early = await withHttpResponse("GET", base + "/stream-wait", async (stream: ClientStream): Result<Int, HttpClientError> => {
        Ok(7)
    })
    #assert(match early { Ok(value) => value == 7, Err(_) => false })
    try {
        val _ = await withHttpResponse("GET", base + "/stream-wait", async (stream: ClientStream): Result<Unit, HttpClientError> => {
            if stream.status == 201 { throw Exception("consumer failed") }
            Ok({})
        })
        throw Exception("missing consumer failure")
    } catch error: Exception { #assert(error.message == "consumer failed") }
    #assert((match await httpGet(base + "/ok") { Ok(value) => value.text(), Err(error) => None }) == Some("ok"))
    print("stream errors and cleanup")
}
'''):
            with self.subTest(mode=app.stem), server() as fixture:
                with running([app, f'http://127.0.0.1:{fixture.server_port}']) as (process, output):
                    self.assertEqual(output.line(timeout=5), b'received headers\n')
                    self.assertEqual(output.line(timeout=8), b'stream errors and cleanup\n')
                    self.assertEqual(process.wait(timeout=5), 0, process.stderr.read().decode())

    def test_stream_cancellation_closes_pending_reads(self):
        for app in self.programs('''
import std.http.{ClientStream, HttpClientError, httpGet, withHttpResponse}
import std.io.{readLine}
import std.os.{args}

async fn main(): Unit {
    val base = match args() { Ok(values) => values[0], Err(error) => throw Exception(error.message()) }
    val task = spawn withHttpResponse("GET", base + "/stream-wait", async (stream: ClientStream): Result<Bytes?, HttpClientError> => {
        print("reading")
        val content = (await stream.read())?
        Ok(content)
    })
    val _ = await blocking { readLine() }
    task.cancel()
    #assert(match awaitOutcome(task) { Cancelled(_) => true, _ => false })
    #assert((match await httpGet(base + "/ok") { Ok(value) => value.text(), Err(error) => None }) == Some("ok"))
    print("stream cancelled")
}
'''):
            with self.subTest(mode=app.stem), server() as fixture:
                with running([app, f'http://127.0.0.1:{fixture.server_port}']) as (process, output):
                    self.assertEqual(output.line(timeout=5), b'reading\n')
                    process.stdin.write(b'cancel\n')
                    process.stdin.flush()
                    self.assertEqual(output.line(timeout=5), b'stream cancelled\n')
                    self.assertEqual(process.wait(timeout=5), 0, process.stderr.read().decode())


if __name__ == '__main__':
    unittest.main()
