from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from platform_cli import executable


COMPILER = Path(sys.argv.pop(1)).resolve()


class StreamContracts(unittest.TestCase):
    def run_program(self, source):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/stream-contracts","version":"1.0.0"}')
            (root / 'src/main.ly').write_text(source, encoding='utf-8')
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    app = executable(root / 'app')
                    built = subprocess.run([COMPILER, 'build', root, '-o', app, *flags], capture_output=True, timeout=45)
                    self.assertEqual(built.returncode, 0, built.stderr.decode())
                    result = subprocess.run([app], cwd=root, capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_file_memory_and_external_streams_use_the_same_contract(self):
        self.run_program('''
import std.io.{ByteBuffer, ByteView, MutableByteView, BufferWriter, MemoryReader, BlockingReader, BlockingWriter}
import std.io.{AsyncReader, File, ReadResult, TransferFailure, copy, copyAsync, readExact, readBytes, writeAll, writeBytes}

class FinalError {
    pub fn readInto(destination: MutableByteView): ReadResult {
        val _ = destination.copyFrom(ByteView.of(b"ab"))
        ReadResult.Failed(2, Error("read failed"))
    }
}

class ShortWriter(val target: BufferWriter) {
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        target.writeSome(source.slice(0, 1))
    }
}

async fn main(): Result<Unit, Error> {
    val buffer = ByteBuffer(8)
    val head = buffer.writable(0, 4)
    val tail = buffer.writable(4, 8)
    head.copyFrom(ByteView.of(b"a\\0cd"))?
    val shared = buffer.view(0, 4)
    val old = shared.snapshot()?
    head.set(0, 88)?
    #assert(old == b"a\\0cd")
    #assert(shared.snapshot()? == b"X\\0cd")
    tail.copyFrom(shared)?
    #assert(match head.copyFrom(shared) { Err(_) => true, _ => false })
    #assert(buffer.view().snapshot()? == b"X\\0cdX\\0cd")

    val output = ByteBuffer(2)
    val writer = BufferWriter(output.writable())
    val copying = copy(FinalError(), ShortWriter(writer), buffer)
    #assert(match copying { Err(error) => error.count == 2 && error.message() == "read failed", _ => false })
    #assert(output.view().snapshot()? == b"ab")
    val exact = readExact(MemoryReader(b"xyz"), buffer.writable())
    #assert(match exact { Err(error) => error.count == 3, _ => false })
    #assert(buffer.view(0, 3).snapshot()? == b"xyz")

    writeBytes("input.bin", b"file\\0data")?
    val file = File.openRead("input.bin")?
    defer file.close()
    val outputFile = File.openWrite("output.bin")?
    #assert(match file.readInto(buffer.writable(0, 0)) { Data(0) => true, _ => false })
    val input = BlockingReader<File>(file) as dyn AsyncReader
    #assert((await copyAsync(input, BlockingWriter<File>(outputFile), ByteBuffer(3)))? == 9)
    outputFile.close()
    #assert(readBytes("output.bin")? == b"file\\0data")
    Ok({})
}
''')

    def test_resource_cleanup_waits_for_children_and_preserves_cancel_and_failure(self):
        self.run_program('''
import std.task.{ResourceScope, withResources, withTimeout}

async fn release(stages: Channel<Int>, id: Int): Unit {
    await sleepMs(1)
    await stages.send(id)
}

async fn main(): Unit {
    val stages = Channel<Int>(12)
    val result = await withResources<Int>(async (scope: ResourceScope): Int => {
        val a = scope.adopt(1, (id: Int) => { release(stages, id) })
        val _ = scope.adopt(a + 1, (id: Int) => { release(stages, id) })
        val _ = spawn async { await stages.send(10) }
        42
    })
    #assert(result == 42)
    #assert(await stages.receive() == Some(10))
    #assert(await stages.receive() == Some(2))
    #assert(await stages.receive() == Some(1))

    val entered = Channel<Unit>(0)
    val task = spawn withResources<Unit>(async (scope: ResourceScope): Unit => {
        val _ = await blocking {
            scope.adopt(3, (id: Int) => { release(stages, id) })
        }
        val _ = scope.adopt(4, async (id: Int): Unit => { throw Exception("cleanup failed") })
        await entered.send({})
        await sleepMs(30000)
    })
    val _ = await entered.receive()
    task.cancel()
    match awaitOutcome(task) {
        Cancelled(failures) => {
            #assert(failures.size == 1)
            #assert(failures[0].message == "cleanup failed")
        },
        _ => throw Exception("the scoped task was not cancelled"),
    }
    #assert(await stages.receive() == Some(3))

    var observed = false
    try {
        val _ = await withResources<Unit>(async (scope: ResourceScope): Unit => {
            val _ = scope.adopt(5, async (id: Int): Unit => { throw Exception("another cleanup") })
            throw Exception("operation failed")
        })
    } catch error: Exception {
        observed = error.message == "operation failed" && error.cleanupFailures.size == 1
    }
    #assert(observed)

    val timeout = awaitOutcome(withResources<Unit>(async (scope: ResourceScope): Unit => {
        val _ = scope.adopt(6, (id: Int) => { release(stages, id) })
        val _ = scope.adopt(7, async (id: Int): Unit => { await sleepMs(30000) }, cleanupTimeoutMs: Some(15))
    }))
    #assert(match timeout { Failed(error) => error.cleanupFailures[0].message == "resource cleanup deadline expired", _ => false })
    #assert(await stages.receive() == Some(6))
}
''')

    def test_async_adapters_reserve_subranges_and_keep_terminal_progress(self):
        self.run_program(r'''
import std.io.{BufferedAsyncReader, ByteBuffer, ByteView, IoErrorKind, LimitedAsyncReader, MutableByteView, ReadResult}

class GatedInput(val ready: Channel<Unit>, val resume: Channel<Unit>) {
    pub async fn readInto(destination: MutableByteView): ReadResult {
        await ready.send({})
        val _ = await resume.receive()
        destination.copyFrom(ByteView.of(b"ab")).unwrap()
        ReadResult.Failed(2, Error("last two bytes"))
    }
}

async fn main(): Result<Unit, Error> {
    val ready = Channel<Unit>(0)
    val resume = Channel<Unit>(0)
    val source = LimitedAsyncReader(GatedInput(ready, resume), 2)
    val buffered = BufferedAsyncReader(source, 4)
    val storage = ByteBuffer(4)
    val reading = spawn buffered.readInto(storage.writable(0, 1))
    val _ = await ready.receive()
    #assert(match storage.view(0, 1).snapshot() { Err(error) => error.kind == IoErrorKind.Busy, _ => false })
    storage.writable().set(2, 90)?
    await resume.send({})
    #assert(match await reading { Data(1) => true, _ => false })
    #assert(match await buffered.readInto(storage.writable(1, 4)) { Failed(1, error) => error.message == "last two bytes", _ => false })
    #assert(storage.view().snapshot()? == b"abZ\0")

    val escaped = await storage.writable(0, 1).withWriteLease<MutableByteView>(async (borrowed: MutableByteView): MutableByteView => { borrowed })?
    #assert(match escaped.set(0, 0) { Err(error) => error.kind == IoErrorKind.Busy, _ => false })
    storage.writable().set(0, 0)?
    val started = Channel<Unit>(0)
    val reserving = spawn storage.view(0, 1).withReadLease<Unit>(async (source: ByteView): Unit => {
        await started.send({})
        await sleepMs(30000)
    })
    val _ = await started.receive()
    #assert(storage.view(0, 1).snapshot()? == b"\0")
    #assert(match storage.writable().set(0, 1) { Err(error) => error.kind == IoErrorKind.Busy, _ => false })
    reserving.cancel()
    #assert(match awaitOutcome(reserving) { Cancelled(_) => true, _ => false })
    storage.writable().set(0, 1)?
    Ok({})
}
''')


if __name__ == '__main__':
    unittest.main()
