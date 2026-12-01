from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()


class Csv(unittest.TestCase):
    def test_streaming_csv(self):
        source = r'''
import std.csv.{AsyncCsvReader, CsvError, CsvErrorKind, CsvOptions, CsvReader, encodeRecord, writeRecord, writeRecordAsync}
import std.io.{BlockingReader, BlockingWriter, BufferWriter, ByteBuffer, ByteView, MemoryReader, MutableByteView, ReadResult}

class Broken {
    pub fn readInto(destination: MutableByteView): ReadResult {
        val prefix = b"first,row\r\nincomplete"
        destination.copyFrom(ByteView.of(prefix)).unwrap()
        ReadResult.Failed(prefix.size, Error("source failed"))
    }
}

async fn main(): Result<Unit, Error> {
    val options = CsvOptions(expectedColumns: Some(3))
    val fields = FrozenList<String>(["a", "雪,\r\n\"\0", ""])
    val bytes = encodeRecord(fields, options)?
    #assert(bytes == "a,\"雪,\r\n\"\"\0\",\r\n".toBytes())
    val stream = CsvReader(MemoryReader(bytes + b"x,\"y\",z"), options, ByteBuffer(1))
    val first = (stream.next()?).unwrap()
    val second = (stream.next()?).unwrap()
    #assert(first.number == 1 && first.fields == fields)
    #assert(second.number == 2 && second.fields == FrozenList<String>(["x", "y", "z"]))
    #assert(stream.next()? == None && stream.next()? == None)

    val empty = CsvReader(MemoryReader(b"\n,\n"), buffer: ByteBuffer(1))
    #assert((empty.next()?).unwrap().fields == FrozenList<String>([""]))
    #assert((empty.next()?).unwrap().fields == FrozenList<String>(["", ""]))
    #assert(empty.next()? == None)
    #assert(CsvReader(MemoryReader(b"")).next()? == None)

    val tsv = CsvOptions(separator: 9)
    val tabbed = FrozenList<String>(["a\tb", "c"])
    val output = ByteBuffer(16)
    val outputStream = BufferWriter(output.writable())
    await writeRecordAsync(BlockingWriter(outputStream), tabbed, tsv)?
    val data = output.view(0, outputStream.written()).snapshot()?
    val asyncReader = AsyncCsvReader(BlockingReader(MemoryReader(data)), tsv, ByteBuffer(1))
    #assert((await asyncReader.next()?).unwrap().fields == tabbed)
    #assert(await asyncReader.next()? == None)

    val malformed = CsvReader(MemoryReader(b"x\n\"y"), buffer: ByteBuffer(2))
    #assert((malformed.next()?).unwrap().fields[0] == "x")
    match malformed.next() {
        Err(error) => {
            val problem = (error.original as? CsvError).unwrap()
            #assert(problem.kind == CsvErrorKind.Invalid && problem.record == Some(2) && problem.byteOffset == Some(4))
        },
        _ => { throw Exception("unterminated CSV field accepted") },
    }
    #assert(malformed.next()? == None)
    val invalid = CsvReader(MemoryReader(b"\xff,\"x\""))
    #assert(match invalid.next() { Err(error) => (error.original as? CsvError).unwrap().kind == CsvErrorKind.InvalidUtf8, _ => false })
    val limited = CsvReader(MemoryReader(b"xx\n"), CsvOptions(maxFieldBytes: 1))
    #assert(match limited.next() { Err(error) => (error.original as? CsvError).unwrap().kind == CsvErrorKind.FieldLimit, _ => false })
    val width = CsvReader(MemoryReader(b"a,b,c\n"), CsvOptions(maxColumns: 2))
    #assert(match width.next() { Err(error) => (error.original as? CsvError).unwrap().kind == CsvErrorKind.ColumnLimit, _ => false })
    val badDelimiters = CsvReader(MemoryReader(b"a\rb"))
    #assert(match badDelimiters.next() { Err(error) => (error.original as? CsvError).unwrap().kind == CsvErrorKind.Invalid, _ => false })

    val broken = CsvReader(Broken())
    #assert((broken.next()?).unwrap().fields[1] == "row")
    #assert(match broken.next() { Err(error) => error.message == "source failed", _ => false })
    #assert(broken.next()? == None)

    val small = BufferWriter(ByteBuffer(2).writable())
    #assert(match writeRecord(small, fields) { Err(failure) => failure.count == 2, _ => false })
    val noOutput = BufferWriter(ByteBuffer(4).writable())
    #assert(match writeRecord(noOutput, fields, CsvOptions(maxRecordBytes: 3)) { Err(failure) => failure.count == 0, _ => false })
    #assert(noOutput.written() == 0)
    Ok({})
}
'''
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/csv","version":"1.0.0"}', encoding='ascii')
            (root / 'src/main.ly').write_text(source, encoding='utf-8')
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    run = subprocess.run([COMPILER, 'run', root, *flags], capture_output=True, timeout=60)
                    self.assertEqual(run.returncode, 0, (run.stdout + run.stderr).decode(errors='replace'))


if __name__ == '__main__':
    unittest.main()
