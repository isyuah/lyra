import gzip
import io
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest
import zlib

from platform_cli import assert_linkage, executable, isolated_environment


COMPILER = Path(sys.argv.pop(1)).resolve()

SOURCE = r'''
import std.compression.{GzipDecoder, GzipEncoder, GzipError, GzipErrorKind}
import std.io.{File, IoError, readBytes, writeBytes}

fn requireIo<T>(result: Result<T, IoError>): T {
    match result { Ok(value) => value, Err(error) => throw Exception(error.message()) }
}

fn requireGzip<T>(result: Result<T, GzipError>): T {
    match result { Ok(value) => value, Err(error) => throw Exception(error.message()) }
}

fn failed<T>(result: Result<T, GzipError>, kind: GzipErrorKind): Bool {
    match result { Ok(_) => false, Err(error) => error.kind == kind }
}

fn encode(): Unit {
    val source = requireIo(File.openRead("原始 🙂.bin"))
    defer source.close()
    val destination = requireIo(File.openWrite("encoded.gz"))
    defer destination.close()
    val encoder = requireGzip(GzipEncoder.open(level: 6, maxInputChunkBytes: 8192))
    defer { val _ = encoder.close() }
    #assert(requireGzip(encoder.push(b"")) == b"")
    #assert(failed(encoder.push(requireIo(readBytes("large.bin"))), GzipErrorKind.InputTooLarge))
    val first = requireGzip(encoder.push(b"first\x00\xff", flush: true))
    requireIo(writeBytes("flush.gz", first))
    requireIo(destination.write(first))
    requireIo(destination.write(requireGzip(encoder.push(b"", flush: true))))
    while true {
        match requireIo(source.read(8192)) {
            None => break,
            Some(content) => requireIo(destination.write(requireGzip(encoder.push(content)))),
        }
    }
    requireIo(destination.write(requireGzip(encoder.finish())))
    #assert(failed(encoder.finish(), GzipErrorKind.Closed))
    requireGzip(encoder.close())
}

fn decode(path: String, destination: File, inputChunkBytes: Int, budget: Int): Unit {
    val source = requireIo(File.openRead(path))
    defer source.close()
    val decoder = requireGzip(GzipDecoder.open(budget, inputChunkBytes, outputChunkBytes: 127))
    defer { val _ = decoder.close() }
    #assert(requireGzip(decoder.read()) == None, "no input yet")
    while true {
        match requireIo(source.read(inputChunkBytes)) {
            None => break,
            Some(content) => requireGzip(decoder.push(content)),
        }
        #assert(failed(decoder.push(b"ignore"), GzipErrorKind.Busy))
        #assert(failed(decoder.finish(), GzipErrorKind.Busy))
        if inputChunkBytes > 1 { gcCollect() }
        while true {
            match requireGzip(decoder.read()) {
                Some(content) => {
                    #assert(content.size > 0 && content.size <= 127)
                    requireIo(destination.write(content))
                },
                None => break,
            }
        }
    }
    requireGzip(decoder.finish())
    #assert(failed(decoder.read(), GzipErrorKind.Closed))
}

fn reject(path: String, expected: GzipErrorKind, budget: Int = 8388608): Unit {
    val decoder = requireGzip(GzipDecoder.open(budget, outputChunkBytes: 101))
    defer { val _ = decoder.close() }
    requireGzip(decoder.push(requireIo(readBytes(path))))
    while true {
        match decoder.read() {
            Err(error) => {
                #assert(error.kind == expected, error.message())
                #assert(failed(decoder.read(), GzipErrorKind.Closed))
                return
            },
            Ok(None) => break,
            Ok(Some(_)) => {},
        }
    }
    #assert(failed(decoder.finish(), expected), path)
    #assert(failed(decoder.read(), GzipErrorKind.Closed))
}

fn main(): Unit {
    #assert(failed(GzipEncoder.open(level: 10), GzipErrorKind.Invalid))
    #assert(failed(GzipEncoder.open(maxInputChunkBytes: 0), GzipErrorKind.Invalid))
    #assert(failed(GzipEncoder.open(maxOutputChunkBytes: 16777217), GzipErrorKind.Invalid))
    #assert(failed(GzipDecoder.open(maxOutputBytes: -1), GzipErrorKind.Invalid))
    #assert(failed(GzipDecoder.open(outputChunkBytes: 0), GzipErrorKind.Invalid))
    val limited = requireGzip(GzipEncoder.open(maxOutputChunkBytes: 1))
    #assert(failed(limited.finish(), GzipErrorKind.OutputTooLarge))
    #assert(failed(limited.push(b"a"), GzipErrorKind.Closed))
    requireGzip(limited.close())
    requireGzip(limited.close())

    val rangeEncoder = requireGzip(GzipEncoder.open(maxInputChunkBytes: 3))
    #assert(failed(rangeEncoder.pushRange(b"small", -1, 2), GzipErrorKind.Invalid))
    #assert(failed(rangeEncoder.pushRange(b"small", 2, 1), GzipErrorKind.Invalid))
    #assert(failed(rangeEncoder.pushRange(b"small", 1, 6), GzipErrorKind.Invalid))
    val ranges = requireIo(File.openWrite("range.gz"))
    requireIo(ranges.write(requireGzip(rangeEncoder.pushRange(b"before\0\xffZafter", 6, 9, flush: true))))
    requireIo(ranges.write(requireGzip(rangeEncoder.finish())))
    ranges.close()

    val emptyEncoder = requireGzip(GzipEncoder.open())
    val emptyDecoder = requireGzip(GzipDecoder.open(maxOutputBytes: 0, outputChunkBytes: 1))
    requireGzip(emptyDecoder.push(requireGzip(emptyEncoder.finish())))
    #assert(requireGzip(emptyDecoder.read()) == None)
    requireGzip(emptyDecoder.finish())

    val decoder = requireGzip(GzipDecoder.open(maxInputChunkBytes: 2))
    #assert(failed(decoder.push(b"123"), GzipErrorKind.InputTooLarge))
    requireGzip(decoder.push(b""))
    #assert(requireGzip(decoder.read()) == None)
    #assert(failed(decoder.finish(), GzipErrorKind.Truncated))
    requireGzip(decoder.close())

    encode()
    val expanded = requireIo(File.openWrite("expanded.bin"))
    decode("members.gz", expanded, 1, 70020)
    expanded.close()
    val roundTrip = requireIo(File.openWrite("roundtrip.bin"))
    decode("encoded.gz", roundTrip, 65536, 180007)
    roundTrip.close()

    reject("crc.gz", GzipErrorKind.InvalidData)
    reject("size.gz", GzipErrorKind.InvalidData)
    reject("garbage.gz", GzipErrorKind.InvalidData)
    reject("zlib.bin", GzipErrorKind.InvalidData)
    reject("truncated.gz", GzipErrorKind.Truncated)
    reject("truncated-member.gz", GzipErrorKind.Truncated)
    reject("members.gz", GzipErrorKind.OutputTooLarge, budget: 70019)
    reject("members.gz", GzipErrorKind.OutputTooLarge, budget: 0)
}
'''

SHARED_STREAMS = r'''
import std.compression.{AsyncCompressionReader, CompressionErrorKind, CompressionFailure, CompressionFormat, CompressionReader, CompressionTransform}
import std.io.{BlockingReader, BlockingWriter, ByteBuffer, ByteView, GrowingBuffer, MemoryReader, copy, copyAsync, readBytes, writeBytes}

fn roundTrip(format: CompressionFormat, name: String, content: Bytes): Result<Unit, Error> {
    val source = MemoryReader(content)
    val encoder = CompressionReader(source, CompressionTransform.encoder(format)?, ByteBuffer(3))
    defer encoder.close()
    val compressed = GrowingBuffer(1000)
    val _ = copy(encoder, compressed, ByteBuffer(1))?
    val wire = compressed.snapshot()
    writeBytes(name + ".out", wire)?

    val decoder = CompressionReader(MemoryReader(wire), CompressionTransform.decoder(format, maxOutputBytes: content.size)?, ByteBuffer(1))
    defer decoder.close()
    val expanded = GrowingBuffer(content.size)
    #assert(copy(decoder, expanded, ByteBuffer(2))? == content.size)
    #assert(expanded.snapshot() == content)
    val short = CompressionReader(MemoryReader(wire), CompressionTransform.decoder(format, maxOutputBytes: 3)?, ByteBuffer(2))
    val smaller = GrowingBuffer(100)
    #assert(match copy(short, smaller, ByteBuffer(7)) {
        Err(error) => error.count == 3 && (error.cause.original as? CompressionFailure).unwrap().kind == CompressionErrorKind.OutputLimit,
        Ok(_) => false,
    })
    #assert(smaller.snapshot() == content.slice(0..<3))
    val truncated = CompressionReader(MemoryReader(wire.slice(0..<wire.size - 1)), CompressionTransform.decoder(format)?, ByteBuffer(1))
    #assert(match copy(truncated, GrowingBuffer(100), ByteBuffer(2)) {
        Err(error) => (error.cause.original as? CompressionFailure).unwrap().kind == CompressionErrorKind.Truncated,
        Ok(_) => false,
    })
    Ok({})
}

async fn main(): Result<Unit, Error> {
    val content = b"one\0two\xffend"
    roundTrip(CompressionFormat.Gzip, "gzip", content)?
    roundTrip(CompressionFormat.Zlib, "zlib", content)?
    roundTrip(CompressionFormat.Deflate, "raw", content)?
    roundTrip(CompressionFormat.Zstd, "zstd", content)?
    val members = readBytes("members.gz")?
    val source = BlockingReader(MemoryReader(members))
    val decoder = AsyncCompressionReader(source, CompressionTransform.decoder(CompressionFormat.Gzip, maxOutputBytes: content.size)?, ByteBuffer(2))
    val sink = GrowingBuffer(content.size)
    #assert((await copyAsync(decoder, BlockingWriter(sink), ByteBuffer(3)))? == content.size)
    #assert(sink.snapshot() == content)
    decoder.close()?
    val empty = CompressionReader(MemoryReader(b"\x28\xb5\x2f\xfd\x20\x00\x01\x00\x00"), CompressionTransform.decoder(CompressionFormat.Zstd, maxOutputBytes: 0)?)
    #assert(copy(empty, GrowingBuffer(0), ByteBuffer(1))? == 0)
    Ok({})
}
'''


class Compression(unittest.TestCase):
    def test_caller_buffers_and_shared_streams(self):
        content = b'one\0two\xffend'
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / 'src').mkdir()
            (root / 'src/main.ly').write_text(SHARED_STREAMS, encoding='utf-8')
            (root / 'lyra.json').write_text('{"name":"test/compression-streams","version":"0.1.0"}', encoding='utf-8')
            (root / 'members.gz').write_bytes(gzip.compress(content[:3], mtime=0) + gzip.compress(content[3:], mtime=0))
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    app = executable(root / ('release' if flags else 'debug'))
                    built = subprocess.run([COMPILER, 'build', root, '-o', app, *flags], capture_output=True, timeout=60)
                    self.assertEqual(built.returncode, 0, built.stderr.decode())
                    assert_linkage(self, app)
                    run = subprocess.run([app], capture_output=True, cwd=root, env=isolated_environment(os.environ), timeout=15)
                    self.assertEqual(run.returncode, 0, run.stderr.decode())
                    for name, window in [('gzip', 31), ('zlib', 15), ('raw', -15)]:
                        self.assertEqual(zlib.decompress((root / (name + '.out')).read_bytes(), wbits=window), content)
                    try:
                        from compression import zstd
                    except ImportError:
                        pass
                    else:
                        self.assertEqual(zstd.decompress((root / 'zstd.out').read_bytes()), content)

    def test_interoperable_bounded_streams(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / 'src').mkdir()
            (root / 'src/main.ly').write_text(SOURCE, encoding='utf-8')
            (root / 'lyra.json').write_text('{"name":"test/compression","version":"0.1.0"}', encoding='utf-8')
            random_payload = random.Random(17).randbytes(180000)
            (root / '原始 🙂.bin').write_bytes(random_payload)
            (root / 'large.bin').write_bytes(random_payload[:8193])

            binary = b'\x00\xff' * 10
            first = io.BytesIO()
            with gzip.GzipFile(filename='payload', mode='wb', fileobj=first, mtime=0) as member:
                member.write(binary)
            compressed = gzip.compress(b'x' * 70000, mtime=0)
            members = first.getvalue() + gzip.compress(b'', mtime=0) + compressed
            fixtures = {
                'members.gz': members,
                'crc.gz': compressed[:-8] + bytes([compressed[-8] ^ 1]) + compressed[-7:],
                'size.gz': compressed[:-4] + bytes([compressed[-4] ^ 1]) + compressed[-3:],
                'garbage.gz': members + b'junk',
                'truncated.gz': compressed[:-1],
                'truncated-member.gz': members + b'\x1f\x8b',
                'zlib.bin': zlib.compress(binary),
            }
            for name, content in fixtures.items():
                (root / name).write_bytes(content)

            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    app = executable(root / ('release' if flags else 'debug'))
                    built = subprocess.run([COMPILER, 'build', root, '-o', app, *flags], capture_output=True, timeout=45)
                    self.assertEqual(built.returncode, 0, built.stderr.decode())
                    assert_linkage(self, app)
                    run = subprocess.run([app], capture_output=True, cwd=root, env=isolated_environment(os.environ), timeout=15)
                    self.assertEqual((run.returncode, run.stdout, run.stderr), (0, b'', b''))
                    partial = zlib.decompressobj(wbits=31)
                    self.assertEqual(partial.decompress((root / 'flush.gz').read_bytes()), b'first\0\xff')
                    self.assertFalse(partial.eof)
                    self.assertEqual(gzip.decompress((root / 'range.gz').read_bytes()), b'\0\xffZ')
                    self.assertEqual(gzip.decompress((root / 'encoded.gz').read_bytes()), b'first\0\xff' + random_payload)
                    self.assertEqual((root / 'expanded.bin').read_bytes(), binary + b'x' * 70000)
                    self.assertEqual((root / 'roundtrip.bin').read_bytes(), b'first\0\xff' + random_payload)


if __name__ == '__main__':
    unittest.main()
