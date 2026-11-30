from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()


class NetworkContracts(unittest.TestCase):
    def test_tcp_udp_and_url(self):
        source = r'''
import std.io.{ByteBuffer, ByteView, ReadResult, readExactAsync, writeAllAsync}
import std.net.{Endpoint, IpAddress, Listener, SocketAddress, TcpConnection, TcpListener, Transport, UdpSocket, withTcp, withTcpListener, withUdpSocket}
import std.task.{ResourceScope, withResources}
import std.url.{Url}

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

async fn main(): Result<Unit, Error> {
    val v4 = IpAddress.parse("127.0.0.1")?
    val v6 = IpAddress.parse("0:0:0:0:0:0:0:1")?
    #assert(v6.toString() == "::1")
    #assert(SocketAddress(v6, 8080, 3).toString() == "[::1%3]:8080")
    await tcp(v4, true)?
    await tcp(v6, false)?
    await udp(v4)?
    await udp(v6)?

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
