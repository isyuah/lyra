import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()


class Toml(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.package = Path(temporary.name)
        self.main = self.package / 'src/main.ly'
        self.main.parent.mkdir()
        (self.package / 'lyra.json').write_text('{"name":"test/toml-example", "version":"0.1.0"}')
        self.env = {**os.environ, 'LYRA_CACHE': str(self.package / 'cache')}

    def command(self, source, command, *args):
        self.main.write_text(source, encoding='utf-8')
        return subprocess.run([COMPILER, command, self.package, *args], capture_output=True, env=self.env, timeout=45)

    def test_real_tables_dotted_keys_arrays_and_roundtrip(self):
        source = r'''#derive(Toml)
struct Host(pub val name: String, pub val port: UInt16 = 8080)
#derive(Toml)
struct Config(pub val title: String, pub val active: Bool, pub val rate: Float32, pub val host: Host,
              pub val mirrors: List<Host>, pub val matrix: List<List<Int>>, pub val note: String? = None,
              val internal: String = title, [tomlName("app.label")] pub val label: String = internal)
fn runConfig(text: String): Result<String,String> {
    val config = decodeConfigToml(text)?
    val again = decodeConfigToml(encodeConfigToml(config))?
    Ok("${again.title}\n${again.active}\n${again.rate}\n${again.host.name}:${again.host.port}\n${again.mirrors[1].name}:${again.mirrors[1].port}\n${again.matrix[1][0]}\n${again.label}\n${again.note == None}")
}
fn main(): Unit {
    val input = "title = \"demo\" # real TOML\nactive = true\nrate = 1.25e1\nhost.name = 'local'\nmatrix = [[0x2A, 3], [1_000]]\n[[mirrors]]\nname = 'one'\n[[mirrors]]\nname = \"two\"\nport = 443\n"
    print(match runConfig(input) { Ok(text) => text, Err(error) => error })
}'''
        for flags in ([], ['--release']):
            with self.subTest(flags=flags):
                result = self.command(source, 'run', *flags)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                self.assertEqual(result.stdout.decode().splitlines(), ['demo', 'true', '12.5', 'local:8080',
                                                                       'two:443', '1000', 'demo', 'true'])

    def test_strict_paths_missing_defaults_and_parser_errors(self):
        source = r'''import std.toml.{parseToml}
#derive(Toml)
struct Record([tomlName("team.name")] pub val name: String, pub val num: Int8)
#derive(Toml)
struct Batch(pub val records: List<Record>, pub val active: Bool = true)
fn show(text: String, loose: Bool): String {
    val result = if loose { decodeBatchTomlIgnoringUnknownFields(text) } else { decodeBatchToml(text) }
    match result { Ok(batch) => batch.records[0].name, Err(error) => error }
}
fn main(): Unit {
    val row = "[[records]]\n\"team.name\" = 'A'\nnum = 7\nupdated = 1979-05-27T07:32:00Z"
    print(show(row, false)); print(show(row, true))
    print(show("records = [{num = 7}]", false))
    print(show("records = [{\"team.name\" = 'A', num = 256}]", true))
    print(show("records = 1", false))
    print(match parseToml("x=1\nx=2") { Ok(_) => "accepted", Err(_) => "duplicate rejected" })
    print(match parseToml("x = null") { Ok(_) => "accepted", Err(_) => "null rejected" })
    print(match parseToml("x = 1\0trailing") { Ok(_) => "accepted", Err(_) => "NUL rejected" })
}'''
        result = self.command(source, 'run')
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout.decode().splitlines(), ['$.records[0].updated: unknown field', 'A',
                         '$.records[0]["team.name"]: expected String', '$.records[0].num: out of range for Int8',
                         '$.records: expected array', 'duplicate rejected', 'null rejected', 'NUL rejected'])

    def test_temporal_derives_keep_type_precision_and_offset(self):
        source = r'''import std.time.{Date as CivilDate, DateTime, LocalDateTime, TimeOfDay}
import std.toml.{parseToml}
#derive(Toml)
struct Date(pub val label: String)
#derive(Toml)
struct Schedule(pub val date: CivilDate, pub val times: List<TimeOfDay>,
                pub val local: LocalDateTime, pub val offset: DateTime, pub val label: Date)

fn check(text: String): Result<Unit,String> {
    val original = decodeScheduleToml(text)?
    val encoded = encodeScheduleToml(original)
    print(encoded)
    val again = decodeScheduleToml(encoded)?
    print(original.date == again.date && original.times[0] == again.times[0] &&
          original.local == again.local && original.offset == again.offset && original.label == again.label)
    print(again.offset.offsetMinutes)
    val node = (parseToml(text)?).field("local")
    print(node.isTemporal())
    print(match node.readDateTime("$.local") { Ok(_) => "accepted", Err(error) => error })
    val unknown = (parseToml("t = 2026-11-01T02:03:04-00:00")?).field("t")
    print(match unknown.readDateTime("$.t") { Ok(_) => "accepted", Err(error) => error })
    print(match parseToml("t = 2026-11-01T02:03:04+01:60") { Ok(_) => "accepted", Err(_) => "offset minute rejected" })
    print(match parseToml("t = 01:02:03.") { Ok(_) => "accepted", Err(_) => "empty fraction rejected" })
    Ok({})
}

fn main(): Unit {
    val text = "date = 2024-02-29\ntimes = [01:02:03.1234567899912345678901, 23:59:59]\nlocal = 2026-11-01 02:03:04.000000001\noffset = 2026-11-01t02:03:04.000001007-05:30\nlabel = {label = 'weekend'}"
    match check(text) { Ok(_) => {}, Err(error) => throw Exception(error) }
}'''
        expected = ['date = 2024-02-29', 'times = [01:02:03.123456789, 23:59:59]',
                    'local = 2026-11-01T02:03:04.000000001', 'offset = 2026-11-01T02:03:04.000001007-05:30',
                    'label = {label = "weekend"}', 'true', '-330', 'true', '$.local: expected DateTime',
                    '$.t: invalid DateTime', 'offset minute rejected', 'empty fraction rejected']
        for flags in ([], ['--release']):
            with self.subTest(flags=flags):
                result = self.command(source, 'run', *flags)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                self.assertEqual(result.stdout.decode().splitlines(), expected)

    def test_scalar_roundtrip_and_ambiguous_none(self):
        source = r'''#derive(Toml)
struct Values(pub val text: String, pub val amount: Float, pub val port: UInt, pub val tag: String? = "fallback")
fn main(): Unit {
    val input = Values("mid\0\u{7f}\t\n\"\\🙂", -0.0, 17)
    val output = encodeValuesToml(input)
    print(match decodeValuesToml(output) { Ok(v) => v.text == input.text && (1.0 / v.amount) < 0.0 && v.port == 17 && (v.tag ?? "") == "fallback", Err(_) => false })
    val zero: Float = 0.0
    print(match decodeValuesToml(encodeValuesToml(Values("inf", 1.0 / zero, 0))) { Ok(v) => v.amount > 1e300, Err(_) => false })
    print(try { encodeValuesToml(Values("", 0.0, 0, None)) } catch error: Exception { error.message })
    print(try { encodeValuesToml(Values("", 0.0, 18446744073709551615)) } catch error: Exception { error.message })
}'''
        result = self.command(source, 'run')
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout.decode().splitlines(), ['true', 'true', '$.tag: cannot omit None with a custom TOML default',
                                                              '$.port: TOML integer exceeds Int64'])

    def test_unrepresentable_types_rejected_at_derive(self):
        for declaration, message in [('struct Bad(pub val data: Option<String?>)', 'no null'),
                                     ('struct Bad(pub val data: List<Int?>)', 'no null'),
                                     ('struct Bad(val id: Int)', 'private TOML field'),
                                     ('class Bad(pub val id: Int)', 'expects a struct')]:
            with self.subTest(declaration=declaration):
                result = self.command('#derive(Toml)\n' + declaration + '\nfn main(): Unit {}', 'check', '--diagnostics=json')
                self.assertNotEqual(result.returncode, 0)
                error, = json.loads(result.stderr)
                self.assertEqual(error['code'], 'LYM0002', error)
                self.assertIn(message, error['message'])

    def test_generic_and_enum_derives_share_defaults_paths_and_codecs(self):
        source = r'''import std.toml.{tomlCodecString}
import std.toml.{tomlCodecOption}
import std.toml.{tomlCodecInt}
import std.toml.{parseToml}
type Counter = UInt16
#derive(Json, Toml)
enum Status<T> { Ready, Failed(T), Retry(T, Counter) }
#derive(Toml)
struct Config<T>(pub val status: Status<T>, pub val count: Counter = 3, pub val events: List<Status<T>> = [])

fn read(text: String, loose: Bool): Result<String,String> {
    val item = tomlCodecConfig(tomlCodecString())
    val parsed = parseToml(text)?
    val config = item.read(if loose { parsed.ignoringUnknownFields() } else { parsed }, "$")?
    Ok(item.write(config, "$", false))
}

fn show(text: String, loose: Bool): String {
    match read(text, loose) { Ok(value) => value, Err(error) => error }
}

fn main(): Unit {
    val ready = Status<String>.Ready
    print(encodeStatusToml(ready, tomlCodecString()))
    print(show("status = { tag = 'Retry', value = ['network', 3] }\n", false))
    print(show("status = { tag = 'Failed', value = true }\n", false))
    print(show("status = { tag = 'Ready', extra = 1 }\n", false))
    print(show("status = { tag = 'Ready', extra = 1 }\n", true))
    val optional = tomlCodecOption(tomlCodecOption(tomlCodecInt()))
    val value: Option<Int?> = Some(None)
    val text = optional.write(value, "$", false)
    print(match parseToml(text) { Ok(node) => optional.read(node, "$") == Ok(value), Err(_) => false })
}'''
        expected = ['tag = "Ready"', 'status = {tag = "Retry", value = ["network",3]}', 'count = 3', 'events = []',
                    '$.status.value: expected String', '$.status.extra: unknown field',
                    'status = {tag = "Ready"}', 'count = 3', 'events = []', 'true']
        for flags in ([], ['--release']):
            with self.subTest(flags=flags):
                result = self.command(source, 'run', *flags)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                self.assertEqual(result.stdout.decode().splitlines(), expected)


if __name__ == '__main__':
    unittest.main()
