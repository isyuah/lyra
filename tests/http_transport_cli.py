from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from tls_fixture import OPENSSL, tls_fixture


COMPILER = Path(sys.argv.pop(1)).resolve()
PROGRAM = r'''
import std.http.{Body, ClientRequest, ClientStream, ClientTransport, Header, HttpClientError, HttpClientErrorKind, HttpClientOptions, HttpError, HttpServerOptions, Request, Response, ResponseWriter, Shutdown, bodyReader, exchange, httpGet, serveTransport, withHttpResponse}
import std.io.{AsyncReader, AsyncWriter, ByteBuffer, ByteView, MutableByteView, ReadResult, TransferFailure, copyAsync, readBytes, readExactAsync, writeAllAsync}
import std.net.{Endpoint, IpAddress, Listener, NetError, NetErrorKind, SocketAddress, TcpConnection, TcpListener, Transport, withTcp, withTcpListener}
import std.os.{args}
import std.task.{ResourceScope, withResources, withTimeout}
import std.text.{StringOps}
import std.tls.{ClientConfig, ServerConfig, TlsListener, accept as acceptTls, connect}
import std.url.{Url}

class Tunnel(val inner: TcpConnection) {
    pub async fn readInto(destination: MutableByteView): ReadResult { await inner.readInto(destination) }
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> { await inner.writeSome(source) }
    pub async fn shutdownWrite(): Result<Unit, NetError> { await inner.shutdownWrite() }
    pub async fn close(): Unit { await inner.close() }
    pub fn negotiatedProtocol(): Bytes? { None }
}

class Payload {
    var count: Int = 0
    init() {}
    pub async fn readInto(destination: MutableByteView): ReadResult {
        if count == 3 { return ReadResult.End(0) }
        count += 1
        if count == 2 { await sleepMs(1) }
        destination.copyFrom(ByteView.of(b"data")).unwrap()
        ReadResult.Data(4)
    }
}

class Substitute {
    pub async fn exchange(request: ClientRequest, options: HttpClientOptions,
        consume: (ClientStream) -> Task<Result<Unit, HttpClientError>>): Result<Unit, HttpClientError> {
        #assert(request.url.requestTarget() == "/sent%2Fhere?")
        var read = false
        val response = ClientStream(299, FrozenList([Header("X-Fake", b"yes")]),
            async (): Result<Bytes?, HttpClientError> => {
                if read { return Ok(None) }
                read = true
                Ok(Some(b"data"))
            }, async (): Unit => {})
        await consume(response)
    }
}

class ShortSink(val failing: Bool) {
    pub var content: Bytes = b""

    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if failing && content.size != 0 {
            content += source.slice(0, 1).snapshot().unwrap()
            return Err(TransferFailure(1, Error("test transport write interrupted"), uncertain: true))
        }
        val count = if source.size < 2 { source.size } else { 2 }
        content += source.slice(0, count).snapshot().unwrap()
        Ok(count)
    }
}

class UploadSubstitute(val sink: ShortSink) {
    pub async fn exchange(request: ClientRequest, options: HttpClientOptions,
        consume: (ClientStream) -> Task<Result<Unit, HttpClientError>>): Result<Unit, HttpClientError> {
        #assert(request.trailerNames.size == 1 && request.trailerNames[0] == "X-Written")
        val trailing = await request.writeBody(sink as dyn AsyncWriter)?
        #assert(trailing.size == 1 && trailing[0].matches("x-written") && trailing[0].value == b"yes")
        val stream = ClientStream(201, FrozenList<Header>([]), async (): Result<Bytes?, HttpClientError> => { Ok(None) }, async (): Unit => {})
        await consume(stream)
    }
}

async fn checkCustomUpload(url: Url): Result<Unit, HttpClientError> {
    var escaped: Option<dyn AsyncWriter> = None
    val request = ClientRequest.streamWithTrailers("POST", url, FrozenList(["X-Written"]),
        async (writer: dyn AsyncWriter): Result<FrozenList<Header>, TransferFailure> => {
            escaped = Some(writer)
            await writeAllAsync(writer, ByteView.of(b"payload"))?
            Ok(FrozenList([Header.text("X-Written", "yes")]))
        })?
    val short = ShortSink(false)
    val response = await exchange<Int>(request, async (stream: ClientStream): Result<Int, HttpClientError> => { Ok(stream.status) },
        transport: UploadSubstitute(short) as dyn ClientTransport)?
    #assert(response == 201 && short.content == b"payload")
    #assert(match await escaped.unwrap().writeSome(ByteView.of(b"late")) {
        Err(error) => error.count == 0 && (error.cause.original as? HttpClientError).unwrap().kind == HttpClientErrorKind.Closed,
        _ => false,
    })

    val failing = ShortSink(true)
    val failed = await exchange<Unit>(request, async (stream: ClientStream): Result<Unit, HttpClientError> => {
        throw Exception("failed writer reached response callback")
    }, transport: UploadSubstitute(failing) as dyn ClientTransport)
    #assert(match failed {
        Err(error) => {
            val failure = error.transfer.unwrap()
            error.kind == HttpClientErrorKind.Body && failure.count == 3 && failure.uncertain
        },
        _ => false,
    })
    #assert(failing.content == b"pay")
    Ok({})
}

async fn handler(request: Request): Response {
    if request.target() == "/manual" { return Response.text(200, "right name") }
    #assert(request.target() == "/a%2Fb/../tail?tag=+&tag=%2B")
    val target = request.url().unwrap()
    #assert(target.pathSegments()[0] == b"a/b")
    #assert(target.queryFields()[0].value == Some(b"+"))
    val fields = request.headerValues("x-binary")
    #assert(fields.size == 2 && fields[0] == b"\xff" && fields[1] == b"two")
    val body = bodyReader(request.payload())
    val data = ByteBuffer(12)
    (await readExactAsync(body, data.writable())).unwrap()
    #assert(match await body.readInto(ByteBuffer(1).writable()) { End(0) => true, _ => false })
    val content = data.view().snapshot().unwrap()
    Response.stream(200, "application/octet-stream", async (output: ResponseWriter): Result<Unit, HttpError> => {
        await output.write(content.slice(0..<5))?
        await output.write(content.slice(5..<content.size))?
        await output.write(b"!")
    }).withHeaderBytes("X-Bytes", b"\xfe").withHeader("X-Bytes", "tail")
}

async fn checkCurl(port: Int, ca: Bytes?): Result<Unit, Error> {
    val scheme = if ca == None { "http" } else { "https" }
    val target = Url.parse("${scheme}://localhost:${port}/a%2Fb/../tail?tag=+&tag=%2B")?
    val request = ClientRequest("POST", target, FrozenList([Header("X-Binary", b"\xff"), Header.text("X-Binary", "two")]),
        Some(Body.Stream(Payload() as dyn AsyncReader)))
    await exchange(request, async (response: ClientStream): Result<Unit, HttpClientError> => {
        #assert(response.status == 200)
        val headers = response.headerValues("X-BYTES")
        #assert(headers.size == 2 && headers[0] == b"\xfe" && headers[1] == b"tail")
        val buffer = ByteBuffer(13)
        val data = await readExactAsync(response, buffer.writable())
        if let Err(error) = data { throw Exception(error.message()) }
        #assert(buffer.view().snapshot().unwrap() == b"datadatadata!")
        #assert(match await response.read() { Ok(None) => true, _ => false })
        Ok({})
    }, options: HttpClientOptions(caPem: ca))?
    Ok({})
}

async fn checkTunnel(port: Int, ca: Bytes, name: String): Result<Bool, Error> {
    val target = Endpoint.Address(SocketAddress(IpAddress.parse("127.0.0.1").unwrap(), port))
    (await withTcp<Result<Bool, Error>>(target, async (tcp: TcpConnection): Result<Bool, Error> => {
        await withResources<Result<Bool, Error>>(async (scope: ResourceScope): Result<Bool, Error> => {
            val result = await connect(scope, Tunnel(tcp) as dyn Transport, ClientConfig(name, ca, FrozenList([b"http/1.1"])))
            val secured = match result { Ok(value) => value, Err(_) => { return Ok(false) } }
            #assert(secured.negotiatedProtocol() == Some(b"http/1.1"))
            await writeAllAsync(secured, ByteView.of(b"GET /manual HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"))?
            val buffer = ByteBuffer(1024)
            var output = b""
            while true {
                val read = await secured.readInto(buffer.writable())
                val count = match read { Data(size) => size, End(size) => size, Failed(_, error) => { return Err(error) } }
                output += buffer.view(0, count).snapshot()?
                if let End(_) = read { break }
            }
            #assert(output.slice((output.size - 10)..<output.size) == b"right name")
            Ok(true)
        })
    }))?
}

async fn forward(input: TcpConnection, output: TcpConnection): Unit {
    match await copyAsync(input, output) {
        Ok(_) => { val _ = await output.shutdownWrite() },
        Err(_) => { await input.close(); await output.close() },
    }
}

async fn relay(proxy: TcpListener, destination: SocketAddress): Result<Unit, Error> {
    (await proxy.withAccepted<Result<Unit, Error>>(async (incoming: TcpConnection): Result<Unit, Error> => {
        (await withTcp<Unit>(Endpoint.Address(destination), async (outgoing: TcpConnection): Unit => {
            val upstream = spawn forward(incoming, outgoing)
            await forward(outgoing, incoming)
            await upstream
        }))?
        Ok({})
    })?)?
    Ok({})
}

async fn throughProxy(destination: SocketAddress, ca: Bytes, name: String): Result<Bool, Error> {
    (await withTcpListener<Result<Bool, Error>>(SocketAddress(destination.ip, 0), async (proxy: TcpListener): Result<Bool, Error> => {
        val forwarding = spawn relay(proxy, destination)
        val result = await checkTunnel(proxy.localAddress().port, ca, name)?
        await forwarding?
        Ok(result)
    }))?
}

class Lifecycle {
    val active: Channel<String> = Channel<String>(0)
    val aborted: Channel<Bool> = Channel<Bool>(1)
    val resume: Channel<Unit> = Channel<Unit>(0)
    init() {}

    async fn handle(request: Request): Response {
        if request.target() == "/aborted" {
            defer { val _ = aborted.trySend(Task.cancelled()) }
            await active.send("aborted")
            while true {
                if let Ok(Some(_)) = await request.readBody() {} else { break }
            }
            await sleepMs(30000)
        }
        if request.target() == "/grace" {
            await active.send("grace")
            val _ = await resume.receive()
            return Response.text(200, "right name")
        }
        await handler(request)
    }
}

async fn checkLifecycle(address: SocketAddress, stop: Shutdown, life: Lifecycle): Result<Unit, Error> {
    (await withTcp<Result<Unit, Error>>(Endpoint.Address(address), async (tcp: TcpConnection): Result<Unit, Error> => {
        await writeAllAsync(tcp, ByteView.of(b"POST /aborted HTTP/1.1\r\nHost: localhost\r\nContent-Length: 12\r\n\r\nab"))?
        #assert(await life.active.receive() == Some("aborted"))
        await tcp.close()
        Ok({})
    })?)?
    #assert(await life.aborted.receive() == Some(true))
    (await withTcp<Result<Unit, Error>>(Endpoint.Address(address), async (tcp: TcpConnection): Result<Unit, Error> => {
        await writeAllAsync(tcp, ByteView.of(b"GET /grace HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"))?
        #assert(await life.active.receive() == Some("grace"))
        stop.request()
        await life.resume.send({})
        val buffer = ByteBuffer(256)
        var response = b""
        while true {
            val step = await tcp.readInto(buffer.writable())
            val count = match step { Data(size) => size, End(size) => size, Failed(_, error) => { return Err(error) } }
            response += buffer.view(0, count).snapshot()?
            if let End(_) = step { break }
        }
        #assert(response.slice((response.size - 10)..<response.size) == b"right name")
        Ok({})
    })?)?
    Ok({})
}

async fn truncate(listener: TcpListener, config: ServerConfig): Result<Unit, Error> {
    await withResources<Result<Unit, Error>>(async (scope: ResourceScope): Result<Unit, Error> => {
        val base = await listener.acceptTransport(scope)?
        val secured = await acceptTls(scope, base, config)?
        await writeAllAsync(secured, ByteView.of(b"prefix"))?
        await secured.close()
        Ok({})
    })
}

async fn checkTlsTruncation(address: SocketAddress, ca: Bytes, config: ServerConfig): Result<Unit, Error> {
    (await withTcpListener<Result<Unit, Error>>(address, async (listener: TcpListener): Result<Unit, Error> => {
        val server = spawn truncate(listener, config)
        (await withTcp<Result<Unit, Error>>(Endpoint.Address(listener.localAddress()), async (tcp: TcpConnection): Result<Unit, Error> => {
            await withResources<Result<Unit, Error>>(async (scope: ResourceScope): Result<Unit, Error> => {
                val secured = await connect(scope, tcp as dyn Transport, ClientConfig("localhost", ca))?
                val buffer = ByteBuffer(6)
                await readExactAsync(secured, buffer.writable())?
                #assert(buffer.view().snapshot()? == b"prefix")
                #assert(match await secured.readInto(buffer.writable()) {
                    Failed(0, error) => (error.original as? NetError).unwrap().kind == NetErrorKind.Truncated,
                    _ => false,
                })
                Ok({})
            })
        })?)?
        await server
    })?)?
    Ok({})
}

async fn probe(ca: Bytes?, config: ServerConfig?): Result<Unit, Error> {
    val address = SocketAddress(IpAddress.parse("127.0.0.1")?, 0)
    (await withTcpListener<Result<Unit, Error>>(address, async (tcp: TcpListener): Result<Unit, Error> => {
        val listener = if let Some(tls) = config { TlsListener(tcp as dyn Listener, tls) as dyn Listener } else { tcp as dyn Listener }
        val stop = Shutdown()
        val life = Lifecycle()
        val server = spawn serveTransport(listener, (request: Request) => { life.handle(request) }, options: HttpServerOptions(streamRequestBody: true), shutdown: stop)
        val port = tcp.localAddress().port
        await checkCurl(port, ca)?
        if let Some(roots) = ca {
            #assert(!(await throughProxy(tcp.localAddress(), roots, "incorrect.example"))?)
            #assert((await throughProxy(tcp.localAddress(), roots, "localhost"))?)
            await checkTlsTruncation(address, roots, config.unwrap())?
            stop.request()
        } else { await checkLifecycle(tcp.localAddress(), stop, life)? }
        await server?
        Ok({})
    })?)?
    Ok({})
}

async fn main(): Result<Unit, Error> {
    val url = "http://local/sent%2Fhere?"
    val mock = ClientRequest("GET", Url.parse(url)?)
    val substitute = Substitute() as dyn ClientTransport
    await exchange(mock, async (response: ClientStream): Result<Unit, HttpClientError> => {
        #assert(response.status == 299 && response.header("x-fake") == Some(b"yes"))
        Ok({})
    }, transport: substitute)?
    val buffered = await httpGet(url, transport: substitute)?
    #assert(buffered.status == 299 && buffered.body == b"data")
    val status = await withHttpResponse<Int>("GET", url, async (response: ClientStream): Result<Int, HttpClientError> => { Ok(response.status) }, transport: substitute)?
    #assert(status == 299)
    #assert(match await httpGet(url, options: HttpClientOptions(maxResponseBytes: 3), transport: substitute) {
        Err(error) => error.kind == HttpClientErrorKind.TooLarge,
        _ => false,
    })
    await checkCustomUpload(Url.parse(url)?)?
    val pem = args()?
    if pem.size == 0 { return await withTimeout(12000, probe(None, None)) }
    val ca = readBytes(pem[0])?
    val config = ServerConfig(readBytes(pem[1])?, readBytes(pem[2])?, FrozenList([b"h2", b"http/1.1"]))
    await withTimeout(12000, probe(Some(ca), Some(config)))
}
'''


TLS_IDENTITIES = r'''
import std.crypto.{Certificate, TrustStore}
import std.io.{ByteBuffer, ByteView, readBytes, readExactAsync, readFile, writeAllAsync}
import std.net.{Endpoint, IpAddress, Listener, SocketAddress, TcpConnection, TcpListener, Transport, withTcp, withTcpListener}
import std.os.{args}
import std.task.{ResourceScope, withResources}
import std.tls.{ClientAuthentication, ClientConfig, NamedIdentity, ServerConfig, TlsIdentity, TlsListener, accept, connect}

async fn server(listener: TcpListener, config: ServerConfig, expected: Bytes): Result<Unit, Error> {
    await withResources<Result<Unit, Error>>(async (scope: ResourceScope): Result<Unit, Error> => {
        val plain = await listener.acceptTransport(scope)?
        val secured = await accept(scope, plain, config)?
        #assert(secured.peerCertificate().unwrap().toDer()? == expected)
        #assert(secured.negotiatedProtocol() == Some(b"lyra-test"))
        await writeAllAsync(secured, ByteView.of(b"ok"))?
        await secured.shutdownWrite()?
        Ok({})
    })
}

async fn main(): Result<Unit, Error> {
    val files = args()?
    val trust = TrustStore.empty()?
    trust.addRoot(Certificate.fromPem(readFile(files[0])?)?)?
    val client = TlsIdentity(readBytes(files[3])?, readBytes(files[4])?)
    val alternate = TlsIdentity(readBytes(files[5])?, readBytes(files[6])?)
    val offered = FrozenList([b"lyra-test"])
    val config = ServerConfig(readBytes(files[1])?, readBytes(files[2])?, offered, Some(ClientAuthentication(trust)),
        FrozenList([NamedIdentity("ALTERNATE.TEST", alternate)]))
    val serverCert = (Certificate.fromPem(readFile(files[5])?)?).toDer()?
    val clientCert = (Certificate.fromPem(readFile(files[3])?)?).toDer()?
    val address = SocketAddress(IpAddress.parse("127.0.0.1")?, 0)
    (await withTcpListener<Result<Unit, Error>>(address, async (listener: TcpListener): Result<Unit, Error> => {
        val serving = spawn server(listener, config, clientCert)
        (await withTcp<Result<Unit, Error>>(Endpoint.Address(listener.localAddress()), async (base: TcpConnection): Result<Unit, Error> => {
            await withResources<Result<Unit, Error>>(async (scope: ResourceScope): Result<Unit, Error> => {
                val secured = await connect(scope, base as dyn Transport,
                    ClientConfig("alternate.test", protocols: offered, identity: Some(client), trustStore: Some(trust)))?
                #assert(secured.peerCertificate().unwrap().toDer()? == serverCert)
                val bytes = ByteBuffer(2)
                await readExactAsync(secured, bytes.writable())?
                #assert(bytes.view().snapshot()? == b"ok")
                #assert(match await secured.readInto(bytes.writable()) { End(0) => true, _ => false })
                Ok({})
            })
        })?)?
        await serving
    })?)?
    Ok({})
}
'''


HEADER_VALUES = r'''
import std.http.{ByteRangeSelection, CookieJar, CookieSameSite, CookieSiteContext, EntityTag, Header, HttpValidators, MediaType, Preconditions, SetCookie, evaluatePreconditions, formatHttpDate, parseHttpDate, selectByteRanges}
import std.io.{ByteView}
import std.time.{Instant}
import std.url.{Url}

async fn main(): Result<Unit, Error> {
    val media = MediaType.parse(b"Text/Plain; CHARSET=utf-8; field=\"a;\\\"b\\\\c\"; raw=\"\xff\"")?
    #assert(media.type == "text" && media.subtype == "plain" && media.parameter("CHARSET") == Some(b"utf-8"))
    #assert(media.parameter("field") == Some(b"a;\"b\\c") && media.parameter("raw") == Some(b"\xff"))
    #assert((MediaType.parse(media.toBytes())?).toBytes() == media.toBytes())
    #assert(match MediaType.parse("text/plain; x=a; X=b") { Err(_) => true, _ => false })
    #assert(match MediaType.parse("text/plain; x=\"a\r\nb\"") { Err(_) => true, _ => false })

    val now = Instant.parse("2026-04-11T04:30:00Z").unwrap()
    val modified = parseHttpDate("Sun, 06 Nov 1994 08:49:37 GMT", now)?
    #assert(formatHttpDate(modified) == "Sun, 06 Nov 1994 08:49:37 GMT")
    #assert((parseHttpDate("Sunday, 06-Nov-94 08:49:37 GMT", now)?).unixSeconds == modified.unixSeconds)
    #assert((parseHttpDate("Sun Nov  6 08:49:37 1994", now)?).unixSeconds == modified.unixSeconds)
    #assert(formatHttpDate(Instant.parse("1969-12-31T23:59:59Z").unwrap()) == "Wed, 31 Dec 1969 23:59:59 GMT")
    val validators = HttpValidators(Some(EntityTag.create(b"current")?), Some(modified), modifiedStrong: true)
    val matching = FrozenList([Header.text("If-None-Match", "W/\"current\", \"some,tag\"")])
    #assert((evaluatePreconditions("GET", matching, true, validators)?) == Preconditions.NotModified)
    #assert((evaluatePreconditions("PUT", matching, true, validators)?) == Preconditions.Failed)
    val ambiguous = FrozenList([Header.text("If-Match", "W/\"current\""), Header.text("If-None-Match", "*")])
    #assert((evaluatePreconditions("GET", ambiguous, true, validators)?) == Preconditions.Failed)
    val modifiedSince = Header.text("If-Modified-Since", formatHttpDate(modified))
    #assert((evaluatePreconditions("HEAD", FrozenList([modifiedSince]), true, validators)?) == Preconditions.NotModified)
    #assert((evaluatePreconditions("GET", FrozenList([Header.text("If-None-Match", "\"other\""), modifiedSince]), true, validators)?) == Preconditions.Proceed)

    val ranges = Header.text("Range", "bytes=0-2, 500-, -2")
    val selection = selectByteRanges("GET", FrozenList([ranges, Header.text("If-Range", "\"current\"")]), 7, validators)?
    #assert(match selection {
        Partial(items) => items.size == 2 && items[0].select(ByteView.of(b"ABCDEFG")).snapshot().unwrap() == b"ABC" &&
            items[1].contentRange(7).value == b"bytes 5-6/7",
        _ => false,
    })
    #assert(match selectByteRanges("GET", FrozenList([ranges, Header.text("If-Range", "W/\"current\"")]), 7, validators)? { Full => true, _ => false })
    #assert(match selectByteRanges("GET", FrozenList([Header.text("Range", "bytes=999999999999999999999-")]), 7)? {
        Unsatisfiable(header) => header.value == b"bytes */7", _ => false,
    })
    #assert(match selectByteRanges("GET", FrozenList([Header.text("Range", "bytes=-999999999999999999999")]), 7)? {
        Partial(items) => items[0].start == 0 && items[0].end == 7, _ => false,
    })

    val url = Url.parse("https://shop.example.test/account/index")?
    val subdomain = Url.parse("https://cdn.example.test/account/")?
    val insecure = Url.parse("http://shop.example.test/account/")?
    val rootPath = Url.parse("https://shop.example.test/")?
    val jar = CookieJar(allowDomain: (domain: String): Bool => { domain == "example.test" })
    val fields = FrozenList([
        Header.text("Set-Cookie", "all=site; Domain=.example.test; Path=/; Secure; SameSite=None"),
        Header.text("Set-Cookie", "token=abc; HttpOnly; Secure; SameSite=Strict"),
        Header.text("Set-Cookie", "all=local; Path=/account; Max-Age=60; Expires=Sun, 06 Nov 1994 08:49:37 GMT"),
        Header.text("Set-Cookie", "__Host-bad=v; Secure; Path=/account"),
        Header.text("Set-Cookie", "global=v; Domain=test"),
    ])
    #assert(jar.store(url, fields, now) == 3)
    #assert(jar.header(url, now: now).unwrap().value == b"token=abc; all=local; all=site")
    #assert(jar.header(url, CookieSiteContext.CrossSite, now).unwrap().value == b"all=site")
    #assert(jar.header(subdomain, now: now).unwrap().value == b"all=site")
    #assert(jar.header(insecure, now: now).unwrap().value == b"all=local")
    #assert(jar.header(rootPath, now: now).unwrap().value == b"all=site")
    #assert(jar.store(insecure, FrozenList([Header.text("Set-Cookie", "token=override; Path=/account")]), now) == 0)
    #assert(jar.store(url, FrozenList([Header.text("Set-Cookie", "all=local; Path=/account; Max-Age=0")]), now) == 1)
    #assert(jar.header(url, now: now).unwrap().value == b"token=abc; all=site")
    val hostOnly = CookieJar()
    #assert(hostOnly.store(url, fields, now) == 2)
    #assert(hostOnly.header(subdomain, now: now) == None)
    val serialized = SetCookie("__Host-token", "v", path: Some("/"), secure: true, sameSite: CookieSameSite.Strict).toHeader()?
    #assert(serialized.value == b"__Host-token=v; Path=/; Secure; SameSite=Strict")
    Ok({})
}
'''


class HttpTransport(unittest.TestCase):
    def run_program(self, tls):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/http-wire","version":"1.0.0"}')
            (root / 'src/main.ly').write_text(PROGRAM, encoding='utf-8')
            credentials = tls_fixture(root / 'certs') if tls else ()
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    command = [COMPILER, 'run', root, *flags]
                    if credentials:
                        command += ['--', *credentials]
                    result = subprocess.run(command, capture_output=True, timeout=70)
                    self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_plain_transport_and_streaming_exchange(self):
        self.run_program(False)

    def test_structured_header_values(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/http-fields","version":"1.0.0"}')
            (root / 'src/main.ly').write_text(HEADER_VALUES, encoding='utf-8')
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    result = subprocess.run([COMPILER, 'run', root, *flags], capture_output=True, timeout=50)
                    self.assertEqual(result.returncode, 0, result.stderr.decode())

    @unittest.skipUnless(OPENSSL, 'requires openssl for the local certificate fixtures')
    def test_tls_transport_and_tunnel_identity(self):
        self.run_program(True)

    @unittest.skipUnless(OPENSSL, 'requires openssl for certificate fixtures')
    def test_mutual_tls_and_named_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/tls-identities","version":"1.0.0"}')
            (root / 'src/main.ly').write_text(TLS_IDENTITIES, encoding='utf-8')
            credentials = tls_fixture(root / 'certs', identities=True)
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    result = subprocess.run([COMPILER, 'run', root, *flags, '--', *credentials], capture_output=True, timeout=50)
                    self.assertEqual(result.returncode, 0, result.stderr.decode())


if __name__ == '__main__':
    unittest.main()
