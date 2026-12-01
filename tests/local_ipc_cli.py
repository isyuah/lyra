from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from uuid import uuid4

from platform_cli import WINDOWS, executable


COMPILER = Path(sys.argv.pop(1)).resolve()

PROGRAM = r'''
import std.fs.{atomicWrite, exists, removeFile}
import std.io.{ByteBuffer, ByteView, readExactAsync, writeAllAsync}
import std.net.{Listener, LocalAddress, LocalConnection, LocalListener, NetError, NetErrorKind, dialLocal, listenLocal, withLocal, withLocalListener}
import std.os.{Platform, args, platform}
import std.task.{ResourceScope, withResources}

async fn peer(listener: dyn Listener): Result<Unit, Error> {
    await withResources<Result<Unit, Error>>(async (scope: ResourceScope): Result<Unit, Error> => {
        val transport = await listener.acceptTransport(scope)?
        val input = ByteBuffer(4)
        await readExactAsync(transport, input.writable())?
        #assert(input.view().snapshot()? == b"hi\0!")
        if platform() == Platform.Linux {
            #assert(match await transport.readInto(input.writable()) { End(0) => true, _ => false })
        }
        await writeAllAsync(transport, ByteView.of(b"ack"))?
        Ok({})
    })
}

async fn client(connection: LocalConnection): Result<Unit, Error> {
    await writeAllAsync(connection, ByteView.of(b"hi\0!"))?
    val shutdown = await connection.shutdownWrite()
    if platform() == Platform.Linux { shutdown? }
    else { #assert(match shutdown { Err(error) => error.kind == NetErrorKind.Unsupported, _ => false }) }
    val input = ByteBuffer(3)
    await readExactAsync(connection, input.writable())?
    #assert(input.view().snapshot()? == b"ack")
    #assert(match await connection.readInto(input.writable()) { End(0) => true, _ => false })
    Ok({})
}

struct Exchange(val server: Result<Unit, Error>, val client: Result<Result<Unit, Error>, NetError>)

async fn exercise(address: LocalAddress, listener: LocalListener): Result<Unit, Error> {
    #assert(match await listenLocal(address) { Err(_) => true, Ok(other) => { await other.close(); false } })
    val cancelled = taskGroup {
        val waiting = spawn listener.accept()
        waiting.cancel()
        awaitOutcome(waiting)
    }
    #assert(match cancelled { Cancelled(_) => true, _ => false })
    for _ in 0..<2 {
        val finished = taskGroup {
            val server = spawn peer(listener as dyn Listener)
            val local = spawn withLocal<Result<Unit, Error>>(address, client)
            Exchange(await server, await local)
        }
        finished.server?
        (finished.client?)?
    }
    val ending = taskGroup {
        val waiting = spawn listener.accept()
        await listener.close()
        await waiting
    }
    #assert(match ending { Err(error) => error.kind == NetErrorKind.Closed, _ => false })
    Ok({})
}

async fn main(): Result<Unit, Error> {
    val name = (args()?)[0]
    val windows = platform() == Platform.Windows
    val address = if windows { LocalAddress.NamedPipe(name) } else { LocalAddress.Unix(name.toBytes()) }
    val other = if windows { LocalAddress.Unix(b"/tmp/lyra-test.sock") } else { LocalAddress.NamedPipe(name) }
    #assert(match await dialLocal(other) { Err(error) => error.kind == NetErrorKind.Unsupported, _ => false })
    val invalid = if windows { LocalAddress.NamedPipe("a/b") } else { LocalAddress.Unix(b"relative") }
    #assert(match await listenLocal(invalid) { Err(error) => error.kind == NetErrorKind.Invalid, _ => false })
    (await withLocalListener<Result<Unit, Error>>(address, (listener: LocalListener) => { exercise(address, listener) })?)?
    if !windows { #assert(!(exists(name)?)) }
    val rebound = await listenLocal(address)?
    if !windows {
        removeFile(name)?
        atomicWrite(name, b"replacement")?
    }
    await rebound.close()
    if !windows {
        #assert(exists(name)?)
        removeFile(name)?
    }
    Ok({})
}
'''


class LocalIpc(unittest.TestCase):
    def test_shared_transport_and_listener_cleanup(self):
        with tempfile.TemporaryDirectory(prefix='lyra-ipc-') as directory:
            root = Path(directory)
            name = f'lyra-test-{uuid4().hex}' if WINDOWS else str(root / 'service.sock')
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/local-ipc","version":"0.1.0"}', encoding='utf-8')
            (root / 'src/main.ly').write_text(PROGRAM, encoding='utf-8')
            app = executable(root / 'ipc')
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    build = subprocess.run([COMPILER, 'build', root, '-o', app, *flags], capture_output=True, timeout=45)
                    self.assertEqual(build.returncode, 0, build.stderr.decode())
                    run = subprocess.run([app, name], capture_output=True, timeout=10)
                    self.assertEqual((run.returncode, run.stdout, run.stderr), (0, b'', b''))


if __name__ == '__main__':
    unittest.main()
