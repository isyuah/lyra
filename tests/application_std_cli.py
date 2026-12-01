from datetime import datetime
import errno
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from platform_cli import executable, running


COMPILER = Path(sys.argv.pop(1)).resolve()


class ApplicationStd(unittest.TestCase):
    def programs(self, source):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        package = Path(temporary.name)
        (package / 'src').mkdir()
        (package / 'lyra.json').write_text('{"name":"test/application-std","version":"0.1.0"}', encoding='utf-8')
        (package / 'src/main.ly').write_text(source, encoding='utf-8')
        for mode, flags in (('debug', []), ('release', ['--release'])):
            with self.subTest(mode=mode):
                app = executable(package / mode)
                result = subprocess.run([COMPILER, 'build', package, *flags, '-o', app], capture_output=True, timeout=40)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
            if result.returncode == 0:
                yield package, app

    def run_app(self, app, *arguments, **options):
        result = subprocess.run([app, *arguments], capture_output=True, timeout=10, **options)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        return result

    def assert_utc_timestamp(self, value):
        self.assertRegex(value, r'\A[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(?:\.[0-9]{1,9})?Z\Z')
        datetime.strptime(value[:19], '%Y-%m-%dT%H:%M:%S')

    def test_jsonl_streams_stdin_and_file_with_recoverable_line_errors(self):
        for package, app in self.programs('''
import std.io.{File}
import std.io.{IoError}
import std.io.{LineReader}
import std.json.{jsonCodecInt}
import std.jsonl.{JsonlErrorKind}
import std.jsonl.{jsonlReader}
import std.os.{args}

fn read(input: LineReader): Result<Unit, IoError> {
    val reader = jsonlReader(input, jsonCodecInt())
    while let Some(row) = reader.next()? {
        val label = match row.value {
            Ok(value) => value.toString(),
            Err(error) => match error.kind { InvalidUtf8 => "utf8", LineTooLong => "limit", Decode(_) => "decode" },
        }
        print("${row.lineNumber}: ${label}")
    }
    Ok({})
}

fn run(): Result<Unit, IoError> {
    val arguments = args()?
    if arguments.size == 0 { return read(LineReader.stdin(maxBytes: 8)?) }
    val file = File.openRead(arguments[0])?
    val input = LineReader.fromFile(file, maxBytes: 8)?
    read(input)?
    file.close()
    match jsonlReader(input, jsonCodecInt()).next() {
        Err(problem) => print(problem.message()),
        Ok(_) => throw Exception("closed input looked like EOF or a record"),
    }
    Ok({})
}

fn main(): Unit { match run() { Ok(_) => {}, Err(problem) => throw Exception(problem.message()) } }
'''):
            data = b'1\r\n\xff\n123456789\n\n{"x":1}\n2'
            expected = b'1: 1\n2: utf8\n3: limit\n4: decode\n5: decode\n6: 2\n'
            result = self.run_app(app, input=data)
            self.assertEqual((result.stdout, result.stderr), (expected, b''))
            path = package / '记录 🙂.jsonl'
            path.write_bytes(data)
            result = self.run_app(app, path)
            self.assertEqual((result.stdout, result.stderr), (expected + b'readLine: file is closed\n', b''))

    def test_cli_uses_actual_arguments_and_reports_bad_options(self):
        for _, app in self.programs('''
import std.cli.{Command}
import std.cli.{parseArgs}

fn main(): Unit {
    val command = Command("stats").option("--input", required: true).option("--limit").flag("--verbose")
    match parseArgs(command) {
        Ok(Run(parsed)) => {
            print(match parsed.value("--input") { None => "absent", Some(value) => "[${value}]" })
            print(match parsed.value("--limit") { None => "absent", Some(value) => "[${value}]" })
            print(parsed.flag("--verbose"))
            for item in parsed.positionals { print(item) }
        },
        Ok(Help(usage)) => print(usage),
        Err(error) => print(error.message()),
    }
}
'''):
            for arguments, output in (
                (('before', '--input=中🙂=rest', '--limit', '-7', '--verbose', '-', '--', '--literal'), '[中🙂=rest]\n[-7]\ntrue\nbefore\n-\n--literal\n'),
                (('--input=',), '[]\nabsent\nfalse\n'),
                (('--input', 'with spaces'), '[with spaces]\nabsent\nfalse\n'),
                (('--verbose',), 'missing required option --input\n'),
                (('--input', '--verbose'), '--input requires a value\n'),
                (('--verbose=1',), '--verbose does not take a value\n'),
                (('--input=one', '--input=two'), '--input was supplied more than once\n'),
                (('--unknown',), 'unknown option --unknown\n'),
                (('--input=one', '--', '--help'), '[one]\nabsent\nfalse\n--help\n'),
                (('--help',), 'Usage: stats [options] [--] [args...]\n\nOptions:\n  --input <value> (required)\n  --limit <value>\n  --verbose\n  -h, --help\n\n'),
            ):
                with self.subTest(arguments=arguments):
                    result = self.run_app(app, *arguments)
                    self.assertEqual((result.stdout.decode(), result.stderr), (output, b''))

    def test_cli_resolves_short_clusters_and_nested_command_scopes(self):
        for _, app in self.programs('''
import std.cli.{Command, parseArgs}

fn main(): Unit {
    val large = Command("large").option("--number", required: true, short: "-n").flag("--quiet", short: "-q")
    val report = Command("report").subcommand(large)
    val cli = Command("data").option("--input", required: true, short: "-i").flag("--verbose", short: "-v").subcommand(report)
    match parseArgs(cli) {
        Ok(Run(root)) => {
            val nested = root.subcommand ?? throw Exception("expected report")
            val chosen = nested.subcommand ?? throw Exception("expected large")
            print("${root.name}/${nested.name}/${chosen.name}")
            print(root.value("--input") ?? "missing")
            print(chosen.value("--number") ?? "missing")
            print(root.flag("--verbose"))
            print(chosen.flag("--quiet"))
            for item in chosen.positionals { print(item) }
        },
        Ok(Help(text)) => print(text),
        Err(problem) => print(problem.message()),
    }
}
'''):
            cases = (
                (('-vi中', 'report', 'large', '-qn=-7', '--', '-q'), 'data/report/large\n中\n-7\ntrue\ntrue\n-q\n'),
                (('-i', 'one', 'report', 'large', '-n', '-4'), 'data/report/large\none\n-4\nfalse\nfalse\n'),
                (('-vi', 'value', '--verbose', 'report', 'large', '-n3'), '--verbose was supplied more than once\n'),
                (('-v=1',), '-v does not take a value\n'),
                (('-i', '-v'), '-i requires a value\n'),
                (('missing',), 'unknown command missing\n'),
                (('report', 'large', '-n3'), 'missing required option --input\n'),
            )
            for argv, expected in cases:
                with self.subTest(argv=argv):
                    self.assertEqual(self.run_app(app, *argv).stdout.decode(), expected)
            help_text = self.run_app(app, 'report', 'large', '-h').stdout.decode()
            self.assertIn('Usage: data report large', help_text)
            self.assertIn('-n, --number <value> (required)', help_text)

    def test_config_precedence_and_source_without_secret(self):
        for package, app in self.programs('''
import std.cli.{Command}
import std.cli.{parseArgs}
import std.config.{Config}
import std.config.{boolKey}
import std.config.{configKey}
import std.config.{intKey}
import std.config.{stringKey}
import std.toml.{tomlCodecInt}

fn main(): Unit {
    val arguments = match parseArgs(Command("config").option("--port").option("--mode").flag("--enabled")) {
        Ok(Run(values)) => values,
        _ => throw Exception("expected parsed arguments"),
    }
    val config = match Config.load(arguments.positionals[0]) {
        Ok(settings) => settings,
        Err(error) => throw Exception(error.message()),
    }
    val port = intKey("server.port", 9000, cliName: Some("--port"), envName: Some("LYRA_STD_TEST_PORT"))
    print(match config.get(port, Some(arguments)) { Ok(value) => value.toString(), Err(error) => error.message() })
    print(match config.get(intKey("server.missing", -1)) { Ok(value) => value.toString(), Err(error) => error.message() })
    print(match config.get(intKey("server.title", 0)) { Ok(value) => value.toString(), Err(error) => error.message() })
    print(match config.get(stringKey("server.title", "default", envName: Some("LYRA_STD_TEST_EMPTY"))) {
        Ok(value) => "[${value}]", Err(error) => error.message(),
    })
    val enabled = boolKey("server.enabled", true, cliName: Some("--enabled"))
    print(match config.get(enabled, Some(arguments)) { Ok(value) => value, Err(error) => throw Exception(error.message()) })
    val mode = configKey("server.mode", tomlCodecInt(), (text) => {
        if text == "proxy" { Ok(1) } else { Err("received ${text}") }
    }, 0, cliName: Some("--mode"))
    print(match config.get(mode, Some(arguments)) { Ok(value) => value.toString(), Err(error) => error.message() })
}
'''):
            path = package / '配置 🙂.toml'
            path.write_text('[server]\nport = 80\ntitle = "TOML 中"\nenabled = false\nmode = 2\n', encoding='utf-8')
            environment = {**os.environ, 'LYRA_STD_TEST_EMPTY': ''}
            environment.pop('LYRA_STD_TEST_PORT', None)
            for cli, env, expected_port, expected_mode in (
                ((), {}, '80', '2'),
                ((), {'LYRA_STD_TEST_PORT': '8080'}, '8080', '2'),
                (('--port=8443', '--enabled', '--mode=proxy'), {'LYRA_STD_TEST_PORT': '8080'}, '8443', '1'),
                (('--port=private-data', '--mode=private-data'), {'LYRA_STD_TEST_PORT': '8080'},
                 'CLI --port: invalid configuration value', 'CLI --mode: invalid configuration value'),
                ((), {'LYRA_STD_TEST_PORT': 'private-data'}, 'env LYRA_STD_TEST_PORT: invalid configuration value', '2'),
            ):
                result = self.run_app(app, path, *cli, env={**environment, **env})
                self.assertEqual(result.stderr, b'')
                self.assertEqual(result.stdout.decode().splitlines(), [expected_port, '-1', f'{path}: server.title: invalid configuration value',
                                                                        '[]', 'true' if '--enabled' in cli else 'false', expected_mode])

    def test_typed_cli_and_completion_share_command_spec(self):
        for _, app in self.programs('''
import std.cli.{CliChoice, Command, ValueArgument, ValueOption, choiceValue, intValue, parseArgs}

fn main(): Unit {
    val modeValue = choiceValue<Int>("mode", [CliChoice<Int>("read", 1), CliChoice<Int>("write", 2)])
    val mode = ValueOption<Int>("--mode", modeValue, required: true, description: "Access mode")
    val ids = ValueOption<Int>("--id", intValue(), repeatable: true)
    val target = ValueArgument<Int>("target", modeValue)
    val others = ValueArgument<Int>("others", intValue(), required: false, repeatable: true)
    val leaf = Command("open").option(mode, short: "-m").option(ids, short: "-i").flag("--verbose", short: "-v")
        .argument(target).argument(others)
    val root = Command("tool").subcommand(leaf)
    val run = parseArgs(root, ["open", "-vmwrite", "--id=1", "-i-2", "read", "17", "-3"]).unwrap()
    val parsed = match run { Run(value) => value.subcommand.unwrap(), _ => throw Exception("expected parsed command") }
    #assert(parsed.option(mode) == Some(2) && parsed.flag("--verbose"))
    #assert(parsed.value("--mode") == Some("write") && parsed.values("--id")[1] == "-2")
    #assert(parsed.optionValues(ids).size == 2 && parsed.optionValues(ids)[1] == -2)
    #assert(parsed.argument(target) == Some(1) && parsed.argumentValues(others)[1] == -3)
    #assert(parsed.option(ValueOption<Int>("--mode", modeValue)) == None)
    #assert(parseArgs(root, ["open", "--mode=private-value", "read"]).isErr())
    #assert(parseArgs(root, ["open", "--mode=read"]).isErr())
    #assert(root.complete([], "op")[0] == "open")
    #assert(root.complete(["open"], "--mode=w")[0] == "--mode=write")
    #assert(root.complete(["open", "-m"], "r")[0] == "read")
    #assert(root.complete(["open"], "-vmw")[0] == "-vmwrite")
    #assert(root.complete(["open", "--mode=read"], "--mo").size == 0)
    #assert(root.complete(["open", "--mode=read", "--"], "wr")[0] == "write")
}
'''):
            self.run_app(app)

    def test_config_sources_layers_and_provenance(self):
        for _, app in self.programs('''
import std.config.{Config, ConfigSource, EnvironmentSource, intKey, requiredKey}
import std.fs.{FileSystem}
import std.io.{IoError}
import std.testing.{MemoryFileSystem}
import std.toml.{tomlCodecString}

class FakeEnvironment() {
    pub fn lookup(name: String): Result<String?, IoError> {
        Ok(if name == "PORT" { Some("9090") } else { None })
    }
}

class RemoteValues() {
    pub fn lookup(path: String): Result<String?, Error> {
        match path { "server.port" => Ok(Some("8765")), "server.failure" => Err(Error("secret")), _ => Ok(None) }
    }
}

fn main(): Unit {
    val fs = MemoryFileSystem()
    #assert(fs.put("config/base.toml", b"[server]\\nport = 8000\\nworkers = 2\\n").isOk())
    val base = Config.loadFrom(fs as dyn FileSystem, "config/base.toml").unwrap()
    val updated = base.withToml("[server]\\nworkers = 4\\n", "overlay.toml").unwrap().withSource("remote", RemoteValues() as dyn ConfigSource)
        .withEnvironment(FakeEnvironment() as dyn EnvironmentSource)
    val port = intKey("server.port", 0, envName: "PORT")
    #assert(base.get(port).unwrap() == 8000)
    #assert(updated.resolve(port).unwrap().source == "env PORT" && updated.get(port).unwrap() == 9090)
    #assert(updated.resolve(intKey("server.port", 0)).unwrap().source == "remote: server.port")
    #assert(updated.resolve(intKey("server.workers", 0)).unwrap().value == 4)
    val failure = updated.get(intKey("server.failure", 1))
    #assert(match failure { Err(problem) => problem.message() == "remote: server.failure: could not read configuration source", _ => false })
    val required = requiredKey("server.token", tomlCodecString(), (text) => { Ok(text) })
    #assert(match updated.get(required) { Err(problem) => problem.message() == "server.token: missing configuration value", _ => false })
    #assert(Config.loadFrom(fs as dyn FileSystem, "config/base.toml", maxBytes: 4).isErr())
}
'''):
            self.run_app(app, env={key: value for key, value in os.environ.items() if key != 'PORT'})

    def test_log_emits_timestamp_trace_and_structured_fields_on_stderr(self):
        for _, app in self.programs(r'''
import std.io.{IoError}
import std.json.{jsonInt}
import std.json.{jsonObject}
import std.log.{LogFormat}
import std.log.{Logger}
import std.task.{withTrace}

fn check(result: Result<Unit, IoError>): Unit {
    match result { Ok(_) => {}, Err(error) => throw Exception(error.message()) }
}

async fn traced(): Unit {
    val logger = Logger("统计🙂", format: LogFormat.Json)
    check(logger.debug("filtered"))
    check(logger.info("first\nsecond", fields: jsonObject().put("delta", jsonInt(9007199254740993)).build()))
}

async fn main(): Unit {
    await withTrace("req-中", traced())
    check(Logger("text").warn("first\nsecond"))
}
'''):
            result = self.run_app(app)
            self.assertEqual(result.stdout, b'')
            structured, text = result.stderr.decode().splitlines()
            event = json.loads(structured)
            self.assert_utc_timestamp(event.pop('time'))
            self.assertEqual(event, {'level': 'INFO', 'logger': '统计🙂', 'message': 'first\nsecond',
                                     'trace': 'req-中', 'fields': {'delta': 9007199254740993}})
            text_time, message = text.split(' ', 1)
            self.assert_utc_timestamp(text_time)
            self.assertEqual(message, r'WARN "text" "first\nsecond"')

    def test_log_sinks_receive_records_with_an_injected_clock(self):
        for _, app in self.programs(r'''
import std.io.{GrowingBuffer, Writer}
import std.log.{LogFormat, LogSink, Logger, WriterSink}
import std.task.{withTrace}
import std.testing.{ManualClock, RecordingLogSink}
import std.time.{ClockSource, Instant}

async fn main(): Unit {
    val start = Instant.parse("2000-01-01T00:00:00Z").unwrap()
    val fake = ManualClock(start)
    val sink = RecordingLogSink()
    val logger = Logger.toSink("worker", sink as dyn LogSink, clock: fake as dyn ClockSource)
    #assert(logger.debug("filtered").isOk())
    await withTrace("task-1", async { #assert(logger.info("logged\nonce").isOk()) })
    val entries = sink.snapshot()
    #assert(entries.size == 1 && entries[0].time == start && entries[0].traceId == Some("task-1"))
    val other = parallel { #assert(logger.info("another domain").isOk()) }
    await other
    #assert(sink.snapshot().size == 2 && entries.size == 1)
    val output = GrowingBuffer(maxBytes: 4096)
    val writer = WriterSink(output as dyn Writer, LogFormat.Json)
    #assert(writer.emit(entries[0]).isOk())
    print(output.snapshot().toString().unwrap())
}
'''):
            result = self.run_app(app)
            self.assertEqual(result.stderr, b'')
            self.assertEqual(json.loads(result.stdout), {'time': '2000-01-01T00:00:00Z', 'level': 'INFO', 'logger': 'worker',
                                                         'trace': 'task-1', 'message': 'logged\nonce'})

    def test_temp_directories_are_removed_on_return_failure_and_cancellation(self):
        for package, app in self.programs('''
import std.fs.{Path, SymlinkKind, atomicWrite, mkdirAll, stat, symlink}
import std.os.{Platform, args, platform}
import std.testing.{withTempDir, withTempDirAsync}

exception FailedTest

fn populate(root: Path): Unit {
    val nested = root.join(Path.fromText("nested").unwrap())
    mkdirAll(nested.text().unwrap()).unwrap()
    atomicWrite(nested.join(Path.fromText("data").unwrap()).text().unwrap(), b"data").unwrap()
}

async fn main(): Unit {
    val parent = Path.fromText(args().unwrap()[0]).unwrap()
    val external = parent.join(Path.fromText("outside").unwrap())
    populate(external)
    val directory = withTempDir<Path>(parent) { path =>
        populate(path)
        if platform() == Platform.Linux {
            symlink(external, path.join(Path.fromText("link").unwrap()), SymlinkKind.Directory).unwrap()
        }
        path
    }.unwrap()
    #assert(stat(directory).unwrap() == None && stat(external).unwrap() != None)

    var failed: Path? = None
    try {
        val _ = withTempDir<Unit>(parent) { path =>
            failed = Some(path)
            populate(path)
            throw FailedTest("primary")
        }
        #assert(false)
    } catch error: FailedTest { #assert(error.message == "primary") }
    #assert(stat(failed.unwrap()).unwrap() == None)

    val ready = Channel<Path>(0)
    val job = spawn withTempDirAsync<Unit>(parent, async (path: Path): Unit => {
        await blocking { populate(path) }
        await ready.send(path)
        await sleepMs(60000)
    })
    val cancelled = (await ready.receive()).unwrap()
    #assert(stat(cancelled).unwrap() != None)
    job.cancel()
    #assert(match awaitOutcome(job) { Cancelled(errors) => errors.size == 0, _ => false })
    #assert(stat(cancelled).unwrap() == None)
}
'''):
            fixture = package / f'{app.name}-fixtures'
            fixture.mkdir()
            self.run_app(app, fixture)
            self.assertEqual(list(fixture.iterdir()), [fixture / 'outside'])

    def test_http_fixture_serves_and_closes_on_all_exit_paths(self):
        for _, app in self.programs('''
import std.http.{HttpClientOptions, Request, Response, httpRequest}
import std.testing.{HttpTestServer, withHttpServer}

exception FailedTest

async fn echo(request: Request): Response { Response.text(200, request.target()) }

async fn main(): Unit {
    val address = (await withHttpServer<String>(echo, async (server: HttpTestServer): String => {
        #assert(server.port > 0)
        val response = (await httpRequest("GET", server.baseUrl + "/test?one=1")).unwrap()
        #assert(response.status == 200 && response.text() == Some("/test?one=1"))
        server.baseUrl
    })).unwrap()
    val options = HttpClientOptions(timeoutMs: 500)
    #assert((await httpRequest("GET", address, options: options)).isErr())

    var failed = ""
    try {
        val _ = await withHttpServer<Unit>(echo, async (server: HttpTestServer): Unit => {
            failed = server.baseUrl
            throw FailedTest("primary")
        })
        #assert(false)
    } catch error: FailedTest { #assert(error.message == "primary") }
    #assert((await httpRequest("GET", failed, options: options)).isErr())

    val ready = Channel<String>(0)
    val running = spawn withHttpServer<Unit>(echo, async (server: HttpTestServer): Unit => {
        await ready.send(server.baseUrl)
        await sleepMs(60000)
    })
    val cancelled = (await ready.receive()).unwrap()
    #assert((await httpRequest("GET", cancelled)).isOk())
    running.cancel()
    #assert(match awaitOutcome(running) { Cancelled(errors) => errors.size == 0, _ => false })
    #assert((await httpRequest("GET", cancelled, options: options)).isErr())
}
'''):
            self.run_app(app)

    @unittest.skipUnless(sys.platform.startswith('linux'), 'POSIX SIGPIPE and FIFO')
    def test_closed_pipe_returns_io_errors_for_log_and_buffered_file_writes(self):
        for package, app in self.programs('''
import std.io.{CloseError}
import std.io.{File}
import std.io.{IoError}
import std.io.{readLine}
import std.log.{Logger}
import std.os.{args}

fn require<T>(result: Result<T, IoError>): T {
    match result { Ok(value) => value, Err(error) => throw Exception(error.message()) }
}

fn outcome(result: Result<Unit, IoError>): Unit {
    print(match result { Ok(_) => 0, Err(error) => error.code() ?? -1 })
}

fn main(): Unit {
    val arguments = require(args())
    if arguments.size == 0 {
        outcome(Logger("worker").info("disconnected log"))
        return
    }
    val sink = require(File.openWrite(arguments[0]))
    print("opened")
    val _ = require(readLine())
    outcome(sink.write(b"flush"))
    outcome(sink.flush())
    var payload = "x"
    for expansion in 0..<16 { payload += payload }
    outcome(sink.write(payload.toBytes()))
    outcome(sink.write(b"close"))
    print(try { sink.close(); false } catch _: CloseError { true })
}
'''):
            reader, writer = os.pipe()
            os.close(reader)
            with os.fdopen(writer, 'wb') as sink:
                result = subprocess.run([app], stdout=subprocess.PIPE, stderr=sink, timeout=10)
            self.assertEqual((result.returncode, result.stdout), (0, f'{errno.EPIPE}\n'.encode()))

            path = package / f'{app.name}.fifo'
            os.mkfifo(path)
            with os.fdopen(os.open(path, os.O_RDONLY | os.O_NONBLOCK), 'rb') as source:
                with running([app, path]) as (process, output):
                    self.assertEqual(output.line(), b'opened\n')
                    source.close()
                    process.stdin.write(b'go\n')
                    process.stdin.flush()
                    self.assertEqual(output.remaining(), f'0\n{errno.EPIPE}\n{errno.EPIPE}\n0\ntrue\n'.encode())
                    self.assertEqual(process.wait(timeout=10), 0, process.stderr.read())


if __name__ == '__main__':
    unittest.main()
