from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from tls_fixture import OPENSSL, tls_fixture


COMPILER = Path(sys.argv.pop(1)).resolve()
PROGRAM = r'''
import std.http.{Body, ClientRequest, ClientStream, ClientTransport, Header, HttpClientError, HttpClientOptions, HttpError, HttpServerOptions, Request, Response, ResponseWriter, Shutdown, bodyReader, exchange, serveTransport}
import std.io.{AsyncReader, ByteBuffer, ByteView, MutableByteView, ReadResult, TransferFailure, copyAsync, readBytes, readExactAsync, writeAllAsync}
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
        val response = ClientStream(299, FrozenList([Header("X-Fake", b"yes")]),
            async (): Result<Bytes?, HttpClientError> => { Ok(None) }, async (): Unit => {})
        await consume(response)
    }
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
    val mock = ClientRequest("GET", Url.parse("http://local/sent%2Fhere?")?)
    await exchange(mock, async (response: ClientStream): Result<Unit, HttpClientError> => {
        #assert(response.status == 299 && response.header("x-fake") == Some(b"yes"))
        Ok({})
    }, transport: Substitute() as dyn ClientTransport)?
    val pem = args()?
    if pem.size == 0 { return await withTimeout(12000, probe(None, None)) }
    val ca = readBytes(pem[0])?
    val config = ServerConfig(readBytes(pem[1])?, readBytes(pem[2])?, FrozenList([b"h2", b"http/1.1"]))
    await withTimeout(12000, probe(Some(ca), Some(config)))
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

    @unittest.skipUnless(OPENSSL, 'requires openssl for the local certificate fixtures')
    def test_tls_transport_and_tunnel_identity(self):
        self.run_program(True)


if __name__ == '__main__':
    unittest.main()
