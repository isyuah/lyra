from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()


class NetworkContracts(unittest.TestCase):
    def test_typed_dns_from_local_resolver(self):
        source = r'''
import std.net.{DnsType, DnsValue, IpAddress, SocketAddress, queryDns}
import std.os.{args}
import std.text.{StringOps}

async fn main(): Result<Unit, Error> {
    val port = (args()?)[0].parseInt().unwrap()
    val server = SocketAddress(IpAddress.parse("127.0.0.1")?, port)
    val address = await queryDns("fixture.test.", DnsType.A, Some(server))?
    #assert(address.size == 1 && address[0].ttlSeconds == 29)
    #assert(match address[0].value { A(ip) => ip.toString() == "192.0.2.10", _ => false })
    val international = await queryDns("Bücher.fixture.test.", DnsType.A, Some(server))?
    #assert(international[0].name == "xn--bcher-kva.fixture.test")
    val text = await queryDns("fixture.test.", DnsType.Txt, Some(server))?
    #assert(text.size == 1)
    #assert(match text[0].value { Txt(parts) => parts.size == 2 && parts[0] == b"one" && parts[1] == b"\0\xff", _ => false })
    Ok({})
}
'''
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as resolver, tempfile.TemporaryDirectory() as directory:
            resolver.bind(('127.0.0.1', 0))
            resolver.settimeout(0.15)
            port = resolver.getsockname()[1]
            stop = threading.Event()

            def serve():
                while not stop.is_set():
                    try:
                        request, sender = resolver.recvfrom(4096)
                    except TimeoutError:
                        continue
                    end = 12
                    while request[end]:
                        end += request[end] + 1
                    end += 5
                    kind = struct.unpack_from('!H', request, end - 4)[0]
                    value = {1: bytes((192, 0, 2, 10)), 16: b'\x03one\x02\x00\xff'}[kind]
                    answer = b'\xc0\x0c' + struct.pack('!HHIH', kind, 1, 29, len(value)) + value
                    response = request[:2] + struct.pack('!HHHHH', 0x8180, 1, 1, 0, 0) + request[12:end] + answer
                    resolver.sendto(response, sender)

            worker = threading.Thread(target=serve)
            worker.start()
            try:
                root = Path(directory)
                (root / 'src').mkdir()
                (root / 'lyra.json').write_text('{"name":"test/typed-dns","version":"1.0.0"}')
                (root / 'src/main.ly').write_text(source, encoding='utf-8')
                for flags in ([], ['--release']):
                    with self.subTest(flags=flags):
                        result = subprocess.run([COMPILER, 'run', root, *flags, '--', str(port)], capture_output=True, timeout=40)
                        self.assertEqual(result.returncode, 0, result.stderr.decode())
            finally:
                stop.set()
                worker.join()

    def test_tcp_udp_and_url(self):
        source = r'''
import std.io.{ByteBuffer, ByteView, ReadResult, readExactAsync, writeAllAsync}
import std.net.{Endpoint, IpAddress, IpPrefix, Listener, NetError, NetErrorKind, Resolver, SocketAddress, TcpConnection, TcpDialOptions, TcpListener, Transport, UdpSocket, dialTcp, domainToAscii, domainToUnicode, interfaceAddresses, parseEndpoint, withTcp, withTcpListener, withUdpSocket}
import std.task.{ResourceScope, withResources, withTimeout}
import std.url.{QueryField, Url, decodeQuery, encodeQuery}

async fn peer(listener: dyn Listener): Result<Unit, Error> {
    await withResources<Result<Unit, Error>>(async (scope: ResourceScope): Result<Unit, Error> => {
        val connection = await listener.acceptTransport(scope)?
        val input = ByteBuffer(3)
        await readExactAsync(connection, input.writable())?
        #assert(input.view().snapshot()? == b"abc")
        #assert(match await connection.readInto(input.writable()) { End(0) => true, _ => false })
        await writeAllAsync(connection, ByteView.of(b"done"))?
        await connection.shutdownWrite()?
        Ok({})
    })
}

async fn tcp(ip: IpAddress, byName: Bool): Result<Unit, Error> {
    (await withTcpListener<Result<Unit, Error>>(SocketAddress(ip, 0), async (listener: TcpListener): Result<Unit, Error> => {
        val local = listener.localAddress()
        #assert(local.port > 0)
        val server = spawn peer(listener as dyn Listener)
        val target = if byName { Endpoint.Host("localhost", local.port) } else { Endpoint.Address(local) }
        (await withTcp<Result<Unit, Error>>(target, async (client: TcpConnection): Result<Unit, Error> => {
            #assert(client.serverName == (if byName { Some("localhost") } else { None }))
            #assert(client.peerAddress().ip.isV6() == ip.isV6())
            await client.setNoDelay(true)?
            await client.setKeepAlive(1)?
            await client.setKeepAlive(0)?
            val output = ByteBuffer(4)
            val reading = spawn client.readInto(output.writable())
            while true {
                if let Err(_) = output.writable().set(0, 0) { break }
                await sleepMs(1)
            }
            reading.cancel()
            #assert(match awaitOutcome(reading) { Cancelled(_) => true, _ => false })
            output.writable().set(0, 0)?
            await writeAllAsync(client, ByteView.of(b"abc"))?
            await client.shutdownWrite()?
            await readExactAsync(client, output.writable())?
            #assert(output.view().snapshot()? == b"done")
            Ok({})
        })?)?
        await server?
        Ok({})
    })?)?
    Ok({})
}

async fn udp(ip: IpAddress): Result<Unit, Error> {
    (await withUdpSocket<Result<Unit, Error>>(SocketAddress(ip, 0), async (sink: UdpSocket): Result<Unit, Error> => {
        (await withUdpSocket<Result<Unit, Error>>(SocketAddress(ip, 0), async (source: UdpSocket): Result<Unit, Error> => {
            if !ip.isV6() {
                await source.setBroadcast(true)?
                await source.setMulticastLoop(false)?
                await source.setMulticastTtl(1)?
            }
            val incoming = ByteBuffer(2)
            await source.send(ByteView.of(b""), sink.localAddress())?
            val empty = await sink.receive(incoming.writable())?
            #assert(empty.count == 0 && !empty.truncated && empty.source.port == source.localAddress().port)
            await source.send(ByteView.of(b"data"), sink.localAddress())?
            val truncated = await sink.receive(incoming.writable())?
            #assert(truncated.count == 2 && truncated.truncated)
            #assert(incoming.view().snapshot()? == b"da")
            Ok({})
        })?)?
        Ok({})
    })?)?
    Ok({})
}

class Candidates(val entries: List<SocketAddress>) {
    pub async fn resolve(host: String, port: Int): Result<List<SocketAddress>, NetError> { Ok(entries) }
}

async fn fallback(v4: IpAddress, v6: IpAddress): Result<Unit, Error> {
    (await withTcpListener<Result<Unit, Error>>(SocketAddress(v4, 0), async (listener: TcpListener): Result<Unit, Error> => {
        val local = listener.localAddress()
        val unavailable = SocketAddress(v6, local.port)
        val target = Endpoint.Host("fixture.test", local.port)
        val candidates = Candidates([unavailable, local])
        val client = await dialTcp(target, candidates as dyn Resolver, TcpDialOptions(10))?
        #assert(client.peerAddress() == local && client.serverName == Some("fixture.test"))
        await client.close()
        val accepted = await listener.accept()?
        await accepted.close()
        #assert(match await dialTcp(target, candidates as dyn Resolver, TcpDialOptions(1)) {
            Err(error) => error.kind == NetErrorKind.Invalid, _ => false,
        })
        #assert(match await dialTcp(target, Candidates([unavailable, unavailable]) as dyn Resolver, TcpDialOptions(10)) {
            Err(_) => true, _ => false,
        })
        Ok({})
    })?)?
    Ok({})
}

async fn multicast(loopback: IpAddress): Result<Unit, Error> {
    val group = IpAddress.parse("239.255.42.99")?
    val wildcard = IpAddress.parse("0.0.0.0")?
    #assert(group.isMulticast() && !loopback.isMulticast() && (IpAddress.parse("ff02::1")?).isMulticast())
    (await withUdpSocket<Result<Unit, Error>>(SocketAddress(wildcard, 0), async (sink: UdpSocket): Result<Unit, Error> => {
        await sink.joinMulticast(group, Some(loopback))?
        (await withUdpSocket<Result<Unit, Error>>(SocketAddress(loopback, 0), async (source: UdpSocket): Result<Unit, Error> => {
            await source.setMulticastInterface(Some(loopback))?
            await source.setMulticastLoop(true)?
            await source.setMulticastTtl(1)?
            await source.send(ByteView.of(b"group"), SocketAddress(group, sink.localAddress().port))?
            val buffer = ByteBuffer(16)
            match awaitOutcome(withTimeout(2000, sink.receive(buffer.writable()))) {
                Completed(Ok(data)) => { #assert(data.count == 5 && buffer.view(0, 5).snapshot()? == b"group") },
                Completed(Err(error)) => { return Err(Error(error)) },
                _ => { return Err(Error("UDP loopback multicast timed out")) },
            }
            await source.setMulticastInterface()?
            Ok({})
        })?)?
        await sink.leaveMulticast(group, Some(loopback))?
        Ok({})
    })?)?
    Ok({})
}

async fn dualStack(v4: IpAddress, v6: IpAddress): Result<Unit, Error> {
    val any = IpAddress.parse("::")?
    (await withTcpListener<Result<Unit, Error>>(SocketAddress(any, 0), async (listener: TcpListener): Result<Unit, Error> => {
        val port = listener.localAddress().port
        val target = Endpoint.Address(SocketAddress(v4, port))
        val one = spawn peer(listener as dyn Listener)
        (await withTcp<Result<Unit, Error>>(target, async (client: TcpConnection): Result<Unit, Error> => {
            await writeAllAsync(client, ByteView.of(b"abc"))?
            await client.shutdownWrite()?
            val buffer = ByteBuffer(4)
            await readExactAsync(client, buffer.writable())?
            #assert(buffer.view().snapshot()? == b"done")
            Ok({})
        })?)?
        await one?
        val next = spawn peer(listener as dyn Listener)
        (await withTcp<Result<Unit, Error>>(Endpoint.Address(SocketAddress(v6, port)), async (client: TcpConnection): Result<Unit, Error> => {
            await writeAllAsync(client, ByteView.of(b"abc"))?
            await client.shutdownWrite()?
            val buffer = ByteBuffer(4)
            await readExactAsync(client, buffer.writable())?
            #assert(buffer.view().snapshot()? == b"done")
            Ok({})
        })?)?
        await next?
        Ok({})
    }, dualStack: true)?)?
    Ok({})
}

async fn main(): Result<Unit, Error> {
    val v4 = IpAddress.parse("127.0.0.1")?
    val v6 = IpAddress.parse("0:0:0:0:0:0:0:1")?
    #assert(v6.toString() == "::1")
    #assert(SocketAddress(v6, 8080, 3).toString() == "[::1%3]:8080")
    #assert(IpAddress.fromBytes(v4.bytes())? == v4 && IpAddress.fromBytes(v6.bytes())? == v6)
    #assert(SocketAddress.parse("[::1%3]:8080")? == SocketAddress(v6, 8080, 3))
    #assert(match parseEndpoint("example.test:443")? { Host(name, port) => name == "example.test" && port == 443, _ => false })
    #assert(match parseEndpoint("Bücher。EXAMPLE:443")? { Host(name, port) => name == "xn--bcher-kva.example" && port == 443, _ => false })
    #assert(domainToAscii("faß.example.")? == "xn--fa-hia.example.")
    #assert(domainToUnicode("XN--BCHER-KVA.example.")? == "bücher.example.")
    #assert(domainToAscii("مثال.إختبار")? == "xn--mgbh0fb.xn--kgbechtv")
    #assert(match domainToAscii("اa.example") { Err(_) => true, _ => false })
    #assert(match domainToAscii("ab\u{200d}cd.example") { Err(_) => true, _ => false })
    #assert(match domainToAscii("xn--not-an-ace-.example") { Err(_) => true, _ => false })
    #assert(match parseEndpoint("[::1]:65536") { Err(_) => true, _ => false })
    val prefix = IpPrefix.parse("127.2.4.5/8")?
    #assert(prefix.toString() == "127.0.0.0/8" && prefix.contains(v4) && !prefix.contains(v6))
    val prefix6 = IpPrefix.parse("2001:db8:ff::aa/41")?
    #assert(prefix6.toString() == "2001:db8:80::/41" && prefix6.contains(IpAddress.parse("2001:db8:a3::1")?))
    #assert(match IpPrefix.parse("127.0.0.0/33") { Err(_) => true, _ => false })
    var loopback = false
    for address in interfaceAddresses()? {
        #assert(address.name != "" && address.prefix.contains(address.ip))
        if address.ip == v4 { loopback = true }
    }
    #assert(loopback)
    await tcp(v4, true)?
    await tcp(v6, false)?
    await dualStack(v4, v6)?
    await fallback(v4, v6)?
    await udp(v4)?
    await udp(v6)?
    await multicast(v4)?

    val url = Url.parse("HTtP://EXAMPLE.com/a%2Fb?q=+&q=%2B&flag&empty=#frag")?
    #assert(url.requestTarget() == "/a%2Fb?q=+&q=%2B&flag&empty=")
    #assert(url.pathSegments().size == 1 && url.pathSegments()[0] == b"a/b")
    val query = url.queryFields()
    #assert(query[0].value == Some(b"+") && query[1].value == Some(b"+"))
    #assert(query[2].value == None && query[3].value == Some(b""))
    val form = url.queryFields(form: true)
    #assert(form[0].value == Some(b" ") && form[1].value == Some(b"+"))
    val base = Url.parse("https://example.com/a/b/c?old")?
    val resolved = base.resolve(Url.parse("../d/%2e?q=a#b")?)?
    #assert(resolved.toString() == "https://example.com/a/d/%2e?q=a#b")
    #assert(resolved.normalized().toString() == "https://example.com/a/d/?q=a#b")
    #assert(url.normalized().toString() == "http://example.com/a%2Fb?q=+&q=%2B&flag&empty=#frag")
    #assert(match Url.parse("http://[a:b:abcd]/%x") { Err(_) => true, _ => false })
    val fields = FrozenList([QueryField(b"q", Some(b"x+y")), QueryField(b"q", Some(b" *~")), QueryField(b"flag", None)])
    #assert(encodeQuery(fields, form: true) == "q=x%2By&q=+*%7E&flag")
    #assert((decodeQuery(encodeQuery(fields, form: true), form: true)?)[1].value == Some(b" *~"))
    val built = Url.absolute("https", "::1", Some(8443), FrozenList([b"a/b", b""]), Some(fields), Some(b"#"))?
    #assert((Url.absolute("https", "Bücher.example")?).host() == Some("xn--bcher-kva.example"))
    #assert(built.toString() == "https://[::1]:8443/a%2Fb/?q=x%2By&q=%20%2A~&flag#%23")
    #assert((built.withQuery(Some(FrozenList<QueryField>([])))?).requestTarget() == "/a%2Fb/?")
    #assert((url.withPathSegments(FrozenList([b"x/y"]))?).toString() == "HTtP://EXAMPLE.com/x%2Fy?q=+&q=%2B&flag&empty=#frag")
    #assert(url.isAbsolute() && !(Url.parse("#local")?).isAbsolute())
    #assert((url.withFragment(Some(b"#中"))?).fragment() == Some("%23%E4%B8%AD"))
    #assert((url.withFragment(Some(b""))?).fragment() == Some(""))
    #assert((url.withFragment(None)?).toString() == "HTtP://EXAMPLE.com/a%2Fb?q=+&q=%2B&flag&empty=")
    Ok({})
}
'''
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/net-contracts","version":"1.0.0"}')
            (root / 'src/main.ly').write_text(source, encoding='utf-8')
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    result = subprocess.run([COMPILER, 'run', root, *flags], capture_output=True, timeout=50)
                    self.assertEqual(result.returncode, 0, result.stderr.decode())


if __name__ == '__main__':
    unittest.main()
