import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()


def literal(hexadecimal):
    return 'b"' + ''.join(f'\\x{byte:02x}' for byte in bytes.fromhex(hexadecimal)) + '"'


class Cbor(unittest.TestCase):
    def run_source(self, source, *flags):
        with tempfile.TemporaryDirectory() as directory:
            package = Path(directory)
            (package / 'src').mkdir()
            (package / 'lyra.json').write_text('{"name":"test/cbor","version":"1.0.0"}', encoding='utf-8')
            (package / 'src/main.ly').write_text(source, encoding='utf-8')
            result = subprocess.run([COMPILER, 'run', package, *flags], capture_output=True, timeout=60,
                                    env={**os.environ, 'LYRA_CACHE': str(package / 'cache')})
            self.assertEqual(result.returncode, 0, (result.stdout + result.stderr).decode(errors='replace'))

    def test_preferred_widths_and_deterministic_keys(self):
        equivalent = {
            '1800': '00', '1817': '17', '190018': '1818', '1a000000ff': '18ff', '1a00000100': '190100',
            '190001': '01', '1bffffffffffffffff': '1bffffffffffffffff',
            '3817': '37', '3900ff': '38ff', '3bffffffffffffffff': '3bffffffffffffffff',
            'fa00000000': 'f90000', 'fa80000000': 'f98000', 'f93e00': 'f93e00', 'f90001': 'f90001',
            'f97bff': 'f97bff', 'fa49742408': 'fa49742408', 'fb3ff199999999999a': 'fb3ff199999999999a',
            'fa7fc02000': 'f97e01', 'f97c01': 'f97c01', 'fb7ff8000000000001': 'fb7ff8000000000001',
            'f9fc00': 'f9fc00', 'f820': 'f820', 'd8184100': 'd8184100', 'dbfffffffffffffffff6': 'dbfffffffffffffffff6',
            '5f42010243030405ff': '450102030405', '7f63e99baa64f09f9982ff': '67e99baaf09f9982',
            '9f018202039f0405ffff': '8301820203820405', 'bf616201616103ff': 'a2616103616201',
            'a68361610203f4617af618640a200af40a0a0a': 'a60a0a18640a200a617af68361610203f4f40a',
            'a2a203040102f46161f5': 'a26161f5a201020304f4',
            'a2f93c00000101': 'a20101f93c0000',
        }
        source = '''import std.cbor.{CborError, encodeCbor, parseCbor}
struct Example(val input: Bytes, val wanted: Bytes)
fn verify(): Result<Unit, CborError> {
    val fixtures = [
'''
        source += ''.join(f'        Example({literal(entry)}, {literal(wanted)}),\n'
                          for entry, wanted in equivalent.items())
        source += '''    ]
    for fixture in fixtures {
        val parsed = parseCbor(fixture.input)?
        gcCollect()
        #assert(encodeCbor(parsed)? == fixture.wanted)
    }
    val unsigned = parseCbor(b"\\x1b\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff")?
    val negative = parseCbor(b"\\x3b\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff")?
    val maximum: UInt64 = 18446744073709551615
    #assert(unsigned.unsigned() == Some(maximum) && unsigned.integer() == None)
    #assert(negative.negativeArgument() == Some(maximum) && negative.integer() == None)
    #assert((parseCbor(b"\\xf9\\x00\\x01")?).float() == Some(0.000000059604644775390625))
    #assert(encodeCbor(parseCbor(b"\\xa2\\x61b\\x01\\x61a\\x02")?, deterministic: false)? == b"\\xa2\\x61b\\x01\\x61a\\x02")
    Ok({})
}
fn main(): Unit { verify().unwrap() }
'''
        for flags in ([], ['--release']):
            with self.subTest(flags=flags):
                self.run_source(source, *flags)

    def test_invalid_items_with_zero_based_locations(self):
        cases = [
            ('1c', 'Malformed', 0), ('f818', 'Malformed', 0), ('f814', 'Malformed', 0),
            ('1b0000', 'Truncated', 3), ('00ff', 'Malformed', 1), ('9f01', 'Truncated', 2),
            ('a101', 'Truncated', 2), ('bf01ff', 'Malformed', 2), ('5f6178ff', 'Malformed', 1),
            ('5f5fff', 'Malformed', 1), ('7f61e9619b61aaff', 'InvalidUtf8', 2), ('63eda080', 'InvalidUtf8', 1),
            ('a20100180101', 'DuplicateKey', 3), ('a2f9000000f9800001', 'DuplicateKey', 5),
            ('a2a201020304f4a203040102f5', 'DuplicateKey', 7), ('bbffffffffffffffff', 'Limit', 0),
            ('c0', 'Truncated', 1), ('ff', 'Malformed', 0), ('', 'Truncated', 0),
        ]
        source = '''import std.cbor.{CborError, CborErrorKind, CborLimits, parseCbor, readCbor}
import std.io.{ByteBuffer, MemoryReader}
struct Example(val input: Bytes, val kind: CborErrorKind, val offset: Int)
fn main(): Unit {
    val fixtures = [
'''
        source += ''.join(f'        Example({literal(entry)}, CborErrorKind.{kind}, {offset}),\n'
                          for entry, kind, offset in cases)
        source += '''    ]
    for fixture in fixtures {
        #assert(match parseCbor(fixture.input) { Err(problem) => problem.kind == fixture.kind && problem.byteOffset == Some(fixture.offset), _ => false })
        #assert(match readCbor(MemoryReader(fixture.input), buffer: ByteBuffer(1)) {
            Err(error) => match error.original as? CborError {
                Some(problem) => problem.kind == fixture.kind && problem.byteOffset == Some(fixture.offset),
                _ => false,
            },
            _ => false,
        })
    }
    #assert(match parseCbor(b"\\x5a\\xff\\xff\\xff\\xff", CborLimits(maxBytes: 16)) { Err(e) => e.kind == CborErrorKind.Limit && e.byteOffset == Some(0), _ => false })
    #assert(match parseCbor(b"\\x9f\\x00\\x01\\xff", CborLimits(maxItems: 2)) { Err(e) => e.kind == CborErrorKind.Limit && e.byteOffset == Some(2), _ => false })
    #assert(match parseCbor(b"\\x81\\x81\\x00", CborLimits(maxDepth: 1)) { Err(e) => e.kind == CborErrorKind.Depth && e.byteOffset == Some(2), _ => false })
    #assert(match parseCbor(b"\\x00\\x01", CborLimits(maxBytes: 1)) { Err(e) => e.kind == CborErrorKind.Limit && e.byteOffset == Some(1), _ => false })
}
'''
        self.run_source(source)

    def test_sync_async_streams_and_composable_codecs(self):
        source = r'''import std.cbor.{CborEntry, CborError, CborErrorKind, CborLimits, cborBytes, cborCodecInt, cborCodecList,
                 cborCodecOption, cborCodecStringMap, cborCodecText, cborFloat, cborInt, cborMap, cborNull,
                 cborSimple, cborTag, cborText, cborUndefined, encodeCbor, readCbor, readCborAsync, writeCbor, writeCborAsync}
import std.collections.{stringMap}
import std.io.{BlockingReader, BlockingWriter, BufferWriter, ByteBuffer, ByteView, MemoryReader, MutableByteView, ReadResult, TransferFailure}

class ShortWriter(val output: BufferWriter) {
    pub fn writeSome(source: ByteView): Result<Int,TransferFailure> {
        output.writeSome(source.slice(0, if source.size < 2 { source.size } else { 2 }))
    }
}
class FailedReader {
    pub fn readInto(destination: MutableByteView): ReadResult {
        destination.copyFrom(ByteView.of(b"\x18")).unwrap()
        ReadResult.Failed(1, Error("reader stopped"))
    }
}
class FailedWriter {
    var first: Bool = true
    pub fn writeSome(source: ByteView): Result<Int,TransferFailure> {
        if first { first = false; return Ok(source.size) }
        Err(TransferFailure(1, Error("writer stopped"), uncertain: true))
    }
}

async fn main(): Result<Unit,Error> {
    val mapping = cborMap([CborEntry(cborText("snow雪"), cborText("value\0🙂")),
                           CborEntry(cborInt(-1), cborTag(21, cborBytes(b"\x00\xff"))),
                           CborEntry(cborSimple(32)?, cborUndefined()),
                           CborEntry(cborInt(1), cborNull())])?
    val bytes = encodeCbor(mapping)?
    val decoded = readCbor(MemoryReader(bytes), limits: CborLimits(maxBytes: bytes.size), buffer: ByteBuffer(1))?
    #assert(decoded.entry(1).unwrap().value.tag() == Some(21))
    #assert(decoded.entry(1).unwrap().value.taggedValue().unwrap().bytes() == Some(b"\x00\xff"))
    #assert(decoded.entry(2).unwrap().value.text() == Some("value\0🙂"))
    val decodedAsync = (await readCborAsync(BlockingReader(MemoryReader(bytes)), buffer: ByteBuffer(1)))?
    #assert(decodedAsync.size() == 4)
    val target = ByteBuffer(bytes.size)
    val transferred = (await writeCborAsync(BlockingWriter(ShortWriter(BufferWriter(target.writable()))), decoded,
                                            limits: CborLimits(maxBytes: bytes.size), buffer: ByteBuffer(5)))?
    #assert(transferred == bytes.size && target.view().snapshot()? == bytes)

    val prefix = ByteBuffer(5)
    val large = cborBytes(b"abcdef")
    #assert(match writeCbor(BufferWriter(prefix.writable()), large, limits: CborLimits(maxBytes: 5), buffer: ByteBuffer(2)) {
        Err(error) => error.count == 5 && (error.cause.original as? CborError).unwrap().kind == CborErrorKind.Limit,
        _ => false,
    })
    #assert(prefix.view().snapshot()? == b"\x46abcd")
    #assert(match readCbor(FailedReader()) { Err(error) => error.message == "reader stopped", _ => false })
    #assert(match writeCbor(FailedWriter(), large, buffer: ByteBuffer(2)) {
        Err(error) => error.count == 3 && error.uncertain && error.message() == "writer stopped", _ => false,
    })
    #assert(match cborMap([CborEntry(cborFloat(0.0), cborNull()), CborEntry(cborFloat(-0.0), cborNull())]) {
        Err(error) => error.kind == CborErrorKind.DuplicateKey, _ => false,
    })

    val option = cborCodecOption(cborCodecOption(cborCodecInt()))
    val nested: Option<Int?> = Some(None)
    #assert(option.encode(nested)? == b"\x81\x80" && option.decode(b"\x81\x80")? == nested)
    #assert(match cborCodecList(cborCodecInt()).decode(b"\x81\xf4") { Err(error) => error.path == Some("$[0]") && error.kind == CborErrorKind.TypeMismatch, _ => false })
    val mapCodec = cborCodecStringMap(cborCodecText())
    val names = stringMap<String>()
    names.put("a", "s");
    val decodedNames = mapCodec.decode(mapCodec.encode(names)?)?
    #assert(decodedNames.get("a") == Some("s"))
    Ok({})
}'''
        for flags in ([], ['--release']):
            with self.subTest(flags=flags):
                self.run_source(source, *flags)


if __name__ == '__main__':
    unittest.main()
