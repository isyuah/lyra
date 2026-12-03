import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()

IMPORTS = '''import std.json.{jsonArray}
import std.json.{jsonBool}
import std.json.{jsonFloat}
import std.json.{jsonInt}
import std.json.{jsonNull}
import std.json.{jsonObject}
import std.json.{jsonString}
import std.json.{parseJson}
'''


class JsonBuilders(unittest.TestCase):
    def run_source(self, source, *flags):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'lyra.json').write_text('{"name":"test/app","version":"0.1.0"}', encoding='utf-8')
            (root / 'src').mkdir()
            (root / 'src/main.ly').write_text(IMPORTS + source, encoding='utf-8')
            run = subprocess.run([COMPILER, 'run', root, *flags], capture_output=True, timeout=60,
                                 env={**os.environ, 'LYRA_CACHE': str(root / 'cache')})
        self.assertEqual(run.returncode, 0, run.stderr.decode())
        return run.stdout.decode().splitlines()

    def test_kind_classifies_parsed_and_built_nodes(self):
        lines = self.run_source(r'''
import std.json.{JsonKind, jsonUInt}

fn main(): Unit {
    val parsed = parseJson(r#"{"values":[null,false,-7,1.0,18446744073709551615,"1"]}"#).unwrap()
    val max: UInt64 = 18446744073709551615
    val items = jsonArray().add(jsonNull()).add(jsonBool(false)).add(jsonInt(-7))
        .add(jsonFloat(1.0)).add(jsonUInt(max)).add(jsonString("1")).build()
    val built = jsonObject().put("values", items).build()
    val expected = [JsonKind.Null, JsonKind.Boolean, JsonKind.Number, JsonKind.Number, JsonKind.Number, JsonKind.String]
    for root in [parsed, built] {
        #assert(root.kind() == JsonKind.Object)
        #assert(root.field("absent").kind() == JsonKind.Missing)
        val values = root.field("values")
        #assert(values.kind() == JsonKind.Array)
        #assert(values.item(values.size()).kind() == JsonKind.Missing)
        for index in 0..<expected.size {
            #assert(values.item(index).kind() == expected[index])
        }
    }
    #assert(parseJson("1e0").unwrap().kind() == JsonKind.Number)
    print("JSON kinds passed")
}
''')
        self.assertEqual(lines, ['JSON kinds passed'])

    def test_numbers_preserve_precision_and_convert_at_the_read_boundary(self):
        lines = self.run_source(r'''
import std.decimal.{Decimal}
import std.json.{JsonKind, jsonDecimal}

fn main(): Unit {
    for text in ["18446744073709551616", "-9223372036854775809", "9007199254740993.0", "1e400", "1e-400"] {
        val node = parseJson(text).unwrap()
        #assert(node.kind() == JsonKind.Number && node.encode() == text)
        val exact = Decimal.parse(text).unwrap()
        #assert(node.readDecimal("$").unwrap() == exact)
        #assert(jsonDecimal(exact).readDecimal("$").unwrap() == exact)
    }
    for text in ["1", "1.0", "1e0", "-1200e-2", "0.00e-400", "1e400", "18446744073709551616"] {
        #assert(parseJson(text).unwrap().isInteger())
    }
    for text in ["1.000000000000000000001", "1200e-3", "1e-400", "true", r#""1""#, "null"] {
        #assert(!parseJson(text).unwrap().isInteger())
    }
    #assert(!parseJson("1.0").unwrap().readInt("$").isOk())
    #assert(!parseJson("18446744073709551616").unwrap().readUInt64("$").isOk())
    #assert(!parseJson("1e400").unwrap().readFloat64("$").isOk())
    #assert(!parseJson("1e40").unwrap().readFloat32("$").isOk())
    #assert(parseJson("-1e-400").unwrap().readFloat64("$").unwrap() == 0.0)
    #assert(parseJson("1.0000000596046448").unwrap().readFloat32("$").unwrap() > 1.0f32)
    #assert(!parseJson("1e-9223372036854775808").isOk())
    val value = parseJson("9007199254740993.0").unwrap().readDecimal("$").unwrap()
    #assert(value.compareNumeric(Decimal.parse("9007199254740992.0").unwrap()) > 0)
    #assert(value.isMultipleOf(Decimal.parse("0.1").unwrap()).unwrap())
    #assert(!Decimal.parse("0.30000000000000000001").unwrap().isMultipleOf(Decimal.parse("0.1").unwrap()).unwrap())
    #assert(Decimal.parse("1e9223372036854775808").unwrap().isMultipleOf(Decimal.parse("0.25").unwrap()).unwrap())
    #assert(!Decimal.parse("1e100000").unwrap().isMultipleOf(Decimal.parse("3").unwrap()).unwrap())
    #assert(!value.isMultipleOf(Decimal.parse("0").unwrap()).isOk())
    print("exact JSON numbers passed")
}
''')
        self.assertEqual(lines, ['exact JSON numbers passed'])

    def test_snapshots_preserve_exact_values_and_insertion_order(self):
        source = r'''
fn main(): Unit {
    val rows = jsonArray().add(jsonInt(-9223372036854775808)).add(jsonNull())
    val before = jsonObject().put("title", jsonString("初🙂\0\"\n"))
    before.put("rows", rows.build()).put("max", jsonInt(9223372036854775807)).put("", jsonObject().build());
    val old = before.build()
    rows.add(jsonBool(true)).add(jsonFloat(-0.0));
    before.put("rows", rows.build()).put("tail", jsonArray().build());
    gcCollect()
    print(old.encode()); print(before.build().encode()); print(old.field("rows").encode())
    print(old.field("rows").item(1).isNull()); print(old.field("absent").missing())
}'''
        expected = ['{"title":"初🙂\\u0000\\\"\\n","rows":[-9223372036854775808,null],"max":9223372036854775807,"":{}}',
                    '{"title":"初🙂\\u0000\\\"\\n","rows":[-9223372036854775808,null,true,-0.0],"max":9223372036854775807,"":{},"tail":[]}',
                    '[-9223372036854775808,null]', 'true', 'true']
        for flags in ([], ['--release']):
            with self.subTest(flags=flags):
                self.assertEqual(self.run_source(source, *flags), expected)

    def test_content_equality_and_indexed_object_lookup(self):
        lines = self.run_source(r'''
import std.collections.{hashSet}
import std.json.{JsonValue, jsonUInt}

fn main(): Unit {
    val original = parseJson(r#"{"a\u0000b":[1.0,-0.0],"a":18446744073709551616}"#).unwrap()
    val reordered = parseJson(r#"{"a":184467440737095516160e-1,"a\u0000b":[1e0,0]}"#).unwrap()
    val different = parseJson(r#"{"a":18446744073709551617,"a\u0000b":[1,0]}"#).unwrap()
    #assert(original == reordered.ignoringUnknownFields() && original.equals(reordered))
    #assert(original != different && original.hashCode() == reordered.hashCode())
    #assert(original.field("a\0b").item(0) == jsonInt(1))
    #assert(original.field("a\0").missing() && original.key(0) == "a\0b")
    #assert(original.field("absent") != jsonNull())
    #assert(original.field("absent") == reordered.field("other"))
    #assert(parseJson("[0,1]").unwrap() != parseJson("[1,0]").unwrap())
    #assert(jsonBool(false) != jsonInt(0) && jsonString("1") != jsonInt(1))
    #assert(parseJson("9007199254740993.0").unwrap() != parseJson("9007199254740992.0").unwrap())
    val decimal = parseJson("-0.0010200").unwrap()
    val scientific = parseJson("-102e-5").unwrap()
    #assert(decimal == scientific && decimal.hashCode() == scientific.hashCode())
    #assert(decimal != parseJson("102e-5").unwrap())
    val max: UInt64 = 18446744073709551615
    #assert(parseJson("18446744073709551615.00").unwrap() == jsonUInt(max))
    val seen = hashSet<JsonValue>()
    #assert(seen.add(original) && !seen.add(reordered) && seen.add(different))

    val object = jsonObject()
    for index in 0..<512 { object.put("key\0" + index.toString(), jsonInt(index)); }
    val before = object.build()
    object.put("key\00", jsonNull());
    val changed = object.build()
    val parsed = parseJson(before.encode()).unwrap()
    gcCollect()
    #assert(parsed == before && changed != before)
    #assert(changed.field("key\00").isNull() && changed.key(0) == "key\00")
    for index in 0..<512 {
        val key = "key\0" + index.toString()
        #assert(before.key(index) == key && before.fieldAt(index) == parsed.field(key))
    }
    #assert(parseJson(r#"{"a\u0000":1,"\u0061\u0000":2}"#).toOption() == None)

    var left = jsonInt(9)
    var right = parseJson("9e0").unwrap()
    for depth in 0..<256 {
        left = jsonArray().add(left).build()
        right = jsonArray().add(right).build()
    }
    #assert(left == right && left.hashCode() == right.hashCode())
    print("JSON content comparison passed")
}
''')
        self.assertEqual(lines, ['JSON content comparison passed'])

    def test_pretty_and_compact_roundtrip(self):
        lines = self.run_source(r'''
fn render(): Result<Unit,String> {
    val parsed = parseJson(r#"{"a":[0.12345678901234568,"\ud83d\ude42"],"path\\part\n":true}"#)?
    val value = jsonObject().put("payload", parsed).build()
    val pretty = value.encode(pretty: true)
    print((parseJson(pretty)?).encode())
    print(pretty)
    Ok({})
}
fn main(): Unit {
    match render() { Ok(_) => {}, Err(error) => throw Exception(error) }
}''')
        expected = {'payload': {'a': [0.12345678901234568, '🙂'], 'path\\part\n': True}}
        self.assertEqual(json.loads(lines[0]), expected)
        self.assertEqual('\n'.join(lines[1:]), json.dumps(expected, ensure_ascii=False, indent=2))

    def test_invalid_values_do_not_mutate_builders(self):
        lines = self.run_source(r'''
fn main(): Unit {
    val object = jsonObject().put("a", jsonInt(7))
    val array = jsonArray().add(jsonNull())
    val missing = object.build().field("unknown")
    print(try { missing.encode() } catch error: Exception { error.message })
    print(try { object.put("a", missing).build().encode() } catch error: Exception { error.message })
    print(try { array.add(missing).build().encode() } catch error: Exception { error.message })
    val zero: Float64 = 0
    for number in [1.0 / zero, -1.0 / zero, zero / zero] {
        print(try { jsonFloat(number).encode() } catch error: Exception { error.message })
    }
    print(object.build().encode()); print(array.build().encode())
}''')
        self.assertEqual(lines, ['JSON cannot encode a missing value; use jsonNull() for null'] * 3 +
                         ['JSON cannot encode a non-finite Float64'] * 3 + ['{"a":7}', '[null]'])

    def test_encoding_matches_parser_nesting_boundary(self):
        lines = self.run_source('''
fn main(): Unit {
    var value = jsonNull()
    for depth in 0..<128 { value = jsonArray().add(value).build() }
    print(match parseJson(value.encode()) { Ok(_) => true, Err(_) => false })
    value = jsonArray().add(value).build()
    print(try { value.encode() } catch error: Exception { error.message })
}''')
        self.assertEqual(lines, ['true', 'JSON nesting exceeds 128 levels'])

    def test_bounded_json_streams_share_the_document_codec(self):
        source = r'''
import std.io.{BlockingReader, BlockingWriter, BufferWriter, ByteBuffer, ByteView, MemoryReader, MutableByteView, ReadResult, TransferFailure}
import std.json.{jsonUInt, readJson, readJsonAsync, writeJson, writeJsonAsync}

class DelayedEnd(val reader: MemoryReader) {
    pub fn readInto(destination: MutableByteView): ReadResult {
        match reader.readInto(destination) {
            End(count) => if count == 0 { ReadResult.End(count) } else { ReadResult.Data(count) },
            other => other,
        }
    }
}

class ShortWriter(val sink: BufferWriter) {
    pub fn writeSome(source: ByteView): Result<Int,TransferFailure> {
        sink.writeSome(source.slice(0, if source.size < 3 { source.size } else { 3 }))
    }
}

class BrokenSource {
    pub fn readInto(destination: MutableByteView): ReadResult {
        destination.copyFrom(ByteView.of(b"null")).unwrap()
        ReadResult.Failed(4, Error("source stopped"))
    }
}

class BrokenSink {
    var first: Bool = true
    pub fn writeSome(source: ByteView): Result<Int,TransferFailure> {
        if first { first = false; return Ok(source.size) }
        Err(TransferFailure(1, Error("sink stopped"), uncertain: true))
    }
}

async fn main(): Result<Unit, Error> {
    val max: UInt64 = 18446744073709551615
    val text = "  " + r#"{"n":18446744073709551615,"cells":[-0.0,1.125e-2,"\ud83d\ude42\u0000\n雪",true,false,null,{},18446744073709551616,9007199254740993.0,1e400],"x\u0000y":1}"# + "\n"
    val original = parseJson(text)?
    #assert(original.field("n").readUInt64("$.n")? == max)
    #assert(jsonUInt(max).encode() == "18446744073709551615")
    #assert(original.field("cells").item(2).readString("$.cells[2]")? == "🙂\0\n雪")
    #assert(original.field("cells").item(7).encode() == "18446744073709551616")
    #assert(original.field("cells").item(8).encode() == "9007199254740993.0")
    #assert(original.field("cells").item(9).encode() == "1e400")
    val pretty = original.encode(pretty: true)
    val decoded = readJson(DelayedEnd(MemoryReader(text.toBytes())), maxBytes: text.byteSize, buffer: ByteBuffer(1))?
    #assert(decoded.encode(pretty: true) == pretty)
    #assert(decoded.field("x\0y").readInt("$")? == 1)
    val decodedAsync = (await readJsonAsync(BlockingReader(MemoryReader(text.toBytes())), buffer: ByteBuffer(1)))?
    gcCollect()
    #assert(decodedAsync.encode() == original.encode())

    val target = ByteBuffer(pretty.byteSize)
    val count = (await writeJsonAsync(BlockingWriter(ShortWriter(BufferWriter(target.writable()))), decodedAsync,
                                      pretty: true, maxBytes: pretty.byteSize, buffer: ByteBuffer(7)))?
    #assert(count == pretty.byteSize && target.view().snapshot()? == pretty.toBytes())
    val prefixTarget = ByteBuffer(20)
    match writeJson(ShortWriter(BufferWriter(prefixTarget.writable())), original, maxBytes: 20, buffer: ByteBuffer(4)) {
        Err(error) => #assert(error.count == 20 && !error.uncertain && error.message() == "JSON exceeds its byte limit"),
        _ => throw Exception("oversize encoding succeeded"),
    }
    #assert(prefixTarget.view().snapshot()? == ByteView.of(original.encode().toBytes()).slice(0, 20).snapshot()?)
    match writeJson(BrokenSink(), original, buffer: ByteBuffer(4)) {
        Err(error) => #assert(error.count == 5 && error.uncertain && error.message() == "sink stopped"),
        _ => throw Exception("sink failure was lost"),
    }
    #assert(match readJson(BrokenSource()) { Err(error) => error.message == "source stopped", _ => false })
    #assert(match readJson(MemoryReader(text.toBytes()), maxBytes: text.byteSize - 1) {
        Err(error) => error.message == "JSON exceeds its byte limit", _ => false,
    })
    #assert(match readJson(MemoryReader(b"\"\xff\""), buffer: ByteBuffer(1)) {
        Err(error) => error.message == "JSON 1:3: string is not UTF-8", _ => false,
    })
    for bad in [r#"{"id":1,"\u0069d":2}"#, r#"{"\u0000":1,"\u0000":2}"#, r#""\ud83d""#, r#""\ude42""#,
                "1e-9223372036854775808", "-01", "1.", "1e+", "[true,]", "{}{}", "[false"] {
        val expected = match parseJson(bad) { Err(error) => error, _ => throw Exception("malformed JSON accepted") }
        #assert(match readJson(MemoryReader(bad.toBytes()), buffer: ByteBuffer(1)) {
            Err(error) => error.message == expected, _ => false,
        })
    }
    print("JSON streams passed")
    Ok({})
}
'''
        for flags in ([], ['--release']):
            with self.subTest(flags=flags):
                self.assertEqual(self.run_source(source, *flags), ['JSON streams passed'])


if __name__ == '__main__':
    unittest.main()
