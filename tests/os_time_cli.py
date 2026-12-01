import ctypes
import os
from pathlib import Path
import signal
import struct
import subprocess
import sys
import tempfile
import time
import unittest

from platform_cli import WINDOWS, executable, running


COMPILER = Path(sys.argv.pop(1)).resolve()


class OsTime(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / 'src').mkdir()
        (self.root / 'lyra.json').write_text('{"name":"test/os-time","version":"0.1.0"}', encoding='utf-8')

    def build(self, source, *flags):
        (self.root / 'src/main.ly').write_text(source, encoding='utf-8')
        app = executable(self.root / 'program')
        done = subprocess.run([COMPILER, 'build', self.root, *flags, '-o', app], capture_output=True, timeout=35)
        self.assertEqual(done.returncode, 0, done.stderr.decode())
        return app

    def test_native_system_paths_terminal_detection_and_duration_text(self):
        source = r'''
import std.fs.{Path, isDir, stat}
import std.io.{stderr, stdin, stdout}
import std.os.{executablePath, executablePathBytes, homeDir, hostname, parentProcessId, processId, tempDir}
import std.time.{Duration, RoundingMode}

async fn main(): Result<Unit, Error> {
    val executable = Path.fromBytes(executablePathBytes()?)?
    #assert(executable.isAbsolute() && executable.text() == Some(executablePath()?))
    #assert(stat(executable)? != None)
    #assert(isDir(homeDir()?)? && isDir(tempDir()?)? && hostname()? != "")
    #assert(processId() > 0 && parentProcessId() != processId())
    #assert(!stdin().isTerminal() && !stdout().isTerminal() && !stderr().isTerminal())
    val interval = Duration.parse("-1h30m.5s12µs")?
    #assert(interval.toString() == "-5400.500012s")
    #assert(Duration.parse(interval.toString())? == interval)
    #assert(interval.totalMilliseconds()? == -5400500 && interval.totalMicroseconds()? == -5400500012)
    #assert(interval.totalSeconds() == -5400 && interval.totalMinutes() == -90 && interval.totalHours() == -1)
    #assert(Duration.fromMilliseconds(-1500).totalSeconds() == -1)
    #assert((interval.abs()?).toString() == "5400.500012s")
    #assert(Duration.fromMicroseconds(-1).toString() == "-0.000001s")
    #assert((Duration.parse("0.0000000002777777777778h")?).totalNanoseconds()? == 1000)
    #assert((Duration.parse("9223372036854775807.999999999s")?).toString() == "9223372036854775807.999999999s")
    #assert((Duration.parse("-9223372036854775808s")?).toString() == "-9223372036854775808s")
    #assert((Duration.parse("-9223372036854775808s")?).abs().isErr())
    #assert(Duration.parse("9223372036854775808s").isErr() && Duration.parse("1 ms").isErr())
    #assert(Duration.fromHours(9223372036854775807).isErr())
    #assert(Duration.fromSeconds(9223372036854775807).totalNanoseconds().isErr())
    val step = Duration.fromMilliseconds(100)
    val half = Duration.fromMilliseconds(-250)
    #assert((half.round(step)?).totalMilliseconds()? == -300)
    #assert((half.round(step, RoundingMode.HalfEven)?).totalMilliseconds()? == -200)
    #assert((Duration.fromMilliseconds(150).round(step, RoundingMode.HalfEven)?).totalMilliseconds()? == 200)
    #assert((half.round(step, RoundingMode.Floor)?).totalMilliseconds()? == -300)
    #assert((half.round(step, RoundingMode.Ceiling)?).totalMilliseconds()? == -200)
    #assert((half.round(step, RoundingMode.TowardZero)?).totalMilliseconds()? == -200)
    #assert((half.round(step, RoundingMode.AwayFromZero)?).totalMilliseconds()? == -300)
    #assert(half.round(step, RoundingMode.Exact).isErr() && half.round(Duration.fromSeconds(0)).isErr())
    #assert(step.round(step, RoundingMode.Exact)? == step)
    val wideStep = Duration.fromSeconds(9223372036854775807)
    #assert(wideStep.round(Duration.fromSeconds(1))? == wideStep)
    #assert(wideStep.round(Duration.fromSeconds(2)).isErr())
    Ok({})
}
'''
        for flags in ([], ['--release']):
            with self.subTest(flags=flags):
                app = self.build(source, *flags)
                result = subprocess.run([app], input=b'', capture_output=True, timeout=8)
                self.assertEqual((result.returncode, result.stdout.decode(), result.stderr.decode()), (0, '', ''))

    def test_exit_codes_and_assertion_source_with_cleanup(self):
        for entry in ('fn', 'async fn'):
            for code in (73, 256):
                with self.subTest(entry=entry, code=code):
                    app = self.build(f'{entry} main(): Int {{ defer print("cleaned"); {code} }}')
                    result = subprocess.run([app], capture_output=True, timeout=8)
                    self.assertEqual(result.stdout, b'cleaned\n')
                    self.assertEqual(result.returncode, 73 if code == 73 else 1)
                    if code == 256:
                        self.assertIn(b'expected an exit code in 0..255', result.stderr)
        app = self.build('''fn main(): Unit {
    var calls = 0
    defer print(calls)
    #assert({ calls += 1; true }, { calls += 100; "unused" })
    #assert({ calls += 1; false }, { calls += 10; "failure detail" })
}
''', '--release')
        result = subprocess.run([app], capture_output=True, timeout=8)
        self.assertEqual((result.returncode, result.stdout), (1, b'12\n'))
        self.assertIn(b'assertion failed: failure detail', result.stderr)
        self.assertIn(b'main.ly:5:6', result.stderr)

    def test_clock_calendar_and_explicit_offset(self):
        app = self.build('''
import std.time.{Clock}
import std.time.{Date}
import std.time.{DateTime}
import std.time.{TimeError}

fn date(value: Result<Date,TimeError>): Date {
    match value { Ok(parsed) => parsed, Err(_) => throw Exception("expected date") }
}
fn time(value: Result<DateTime,TimeError>): DateTime {
    match value { Ok(parsed) => parsed, Err(_) => throw Exception("expected timestamp") }
}

async fn main(): Unit {
    val leap = date(Date.parse("2024-02-29"))
    #assert(leap.year == 2024 && leap.month == 2 && leap.day == 29)
    #assert(match Date.parse("2026-02-29") { Err(InvalidDate) => true, _ => false })
    #assert(match DateTime.parse("2026-12-31T23:59:59") { Err(InvalidDateTime) => true, _ => false })
    val stamp = time(DateTime.parse("1970-01-01T01:00:00.123456789+01:00"))
    #assert(stamp.unixSeconds == 0 && stamp.unixMs() == 123 && stamp.nanosecond == 123456789 && stamp.offsetMinutes == 60)
    #assert(stamp.formatUtc() == "1970-01-01T00:00:00.123456789Z")
    #assert(stamp.toString() == "1970-01-01T01:00:00.123456789+01:00")
    #assert(stamp.date().toString() == "1970-01-01")
    val start = Clock.monotonicMs()
    await sleepMs(25)
    #assert(Clock.monotonicMs() > start)
    print(Clock.now().unixMs())
}
''')
        before = time.time_ns() // 1_000_000
        result = subprocess.run([app], capture_output=True, timeout=8)
        after = time.time_ns() // 1_000_000
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertLessEqual(before, int(result.stdout))
        self.assertLessEqual(int(result.stdout), after)

    def test_typed_time_arithmetic_and_injected_clock(self):
        app = self.build('''
import std.task.{remaining, sleep, withDeadline}
import std.time.{Clock, ClockSource, Date, Duration, Instant, ManualClock}

async fn main(): Unit {
    val start = Instant.parse("2024-02-29T23:59:59.999999999Z").unwrap()
    val manual = ManualClock(start)
    val injected = manual as dyn ClockSource
    val before = injected.monotonic()
    val nanos = Duration.fromNanoseconds(2)
    #assert(manual.advance(nanos).isOk())
    #assert(injected.now().toString() == "2024-03-01T00:00:00.000000001Z")
    #assert(injected.now().durationSince(start) == nanos)
    #assert(injected.monotonic().durationSince(before) == nanos)
    #assert(before.durationSince(injected.monotonic()) == Duration.fromParts(0, -2).unwrap())
    manual.setWall(start)
    #assert(injected.now() == start && injected.monotonic().durationSince(before) == nanos)
    #assert(manual.advance(Duration.fromNanoseconds(-1)).isErr())
    #assert(Date.parse("2024-02-28").unwrap().addDays(2).unwrap().toString() == "2024-03-01")
    #assert(Duration.fromSeconds(9223372036854775807).add(Duration.fromSeconds(1)).isErr())
    #assert(Duration.fromSeconds(9223372036854775807).multiply(9223372036854775807).isErr())
    #assert(Duration.fromNanoseconds(-15).divide(2).unwrap() == Duration.fromNanoseconds(-7))
    #assert(remaining() == None)
    val deadline = Clock.monotonic().add(Duration.fromMilliseconds(20)).unwrap()
    #assert(match awaitOutcome(withDeadline(deadline, sleep(Duration.fromSeconds(10)))) {
       Cancelled(_) => true, _ => false,
    })
}
''')
        result = subprocess.run([app], capture_output=True, timeout=8)
        self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_tzif_gap_overlap_and_future_rules(self):
        zone = self.root / 'zone.tzif'
        names = b'EST\x00EDT\x00'
        transition = 1710054000, 1730613600
        types = struct.pack('>lBBlBB', -18000, 0, 0, -14400, 1, 4)
        header = struct.pack('>4sc15x6I', b'TZif', b'2', 0, 0, 0, len(transition), 2, len(names))
        zone.write_bytes(header + struct.pack('>ll', *transition) + b'\x01\x00' + types + names
                         + header + struct.pack('>qq', *transition) + b'\x01\x00' + types + names
                         + b'\nEST5EDT,M3.2.0,M11.1.0\n')
        app = self.build('''
import std.io.{readBytes}
import std.os.{args}
import std.time.{Instant, LocalDateTime, TimeZone}

fn main(): Unit {
    val data = readBytes(args().unwrap()[0]).unwrap()
    #assert(TimeZone.fromTzif("bad", b"TZif").isErr())
    #assert(TimeZone.load("../invalid").isErr())
    val zone = TimeZone.fromTzif("sample", data).unwrap()
    val spring = LocalDateTime.parse("2024-03-10T02:30:00").unwrap()
    val autumn = LocalDateTime.parse("2024-11-03T01:30:00.0123").unwrap()
    #assert(match zone.resolve(spring).unwrap() { Gap => true, _ => false })
    #assert(match zone.resolve(autumn).unwrap() {
        Ambiguous(times) => {
            #assert(times.size == 2 && times[0].offsetSeconds == -14400 && times[1].offsetSeconds == -18000)
            times[0].instant.toString() == "2024-11-03T05:30:00.0123Z" && times[1].instant.toString() == "2024-11-03T06:30:00.0123Z"
        },
        _ => false,
    })
    val future = Instant.parse("2050-07-01T04:00:00Z").unwrap()
    val summer = zone.at(future).unwrap()
    #assert(summer.abbreviation == "EDT" && summer.daylightSaving && summer.local.toString() == "2050-07-01T00:00:00")
    val named = TimeZone.load("America/New_York").unwrap()
    #assert(named.at(future).unwrap().local == summer.local)
    #assert(match named.resolve(autumn).unwrap() { Ambiguous(times) => times.size == 2, _ => false })
    #assert(TimeZone.load("Asia/Kathmandu").unwrap().at(future).unwrap().offsetSeconds == 20700)
    #assert(TimeZone.load("Not/A_Zone").isErr())
    val utc = TimeZone.fixed("UTC").unwrap()
    #assert(utc.at(future).unwrap().local.toString() == "2050-07-01T04:00:00")
}
''')
        result = subprocess.run([app, zone], capture_output=True, timeout=8)
        self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_async_permits_return_after_cancellation_and_failure(self):
        app = self.build('''
import std.sync.{AsyncMutex, AsyncSemaphore, Once}

async fn main(): Unit {
    val once = Once()
    var initialized = 0
    try { once.run { throw Exception("retry") } } catch _: Exception {}
    once.run { initialized += 1 }
    once.run { initialized += 1 }
    #assert(initialized == 1)

    val semaphore = AsyncSemaphore(2)
    val entered = Channel<Unit>(0)
    val holding = spawn semaphore.withPermits<Unit>(2, async (): Unit => {
        await entered.send({})
        await sleepMs(60000)
    })
    val _ = await entered.receive()
    val waiting = spawn semaphore.withPermit<Unit>(async (): Unit => { throw Exception("cancelled waiter entered") })
    await sleepMs(1)
    waiting.cancel()
    #assert(match awaitOutcome(waiting) { Cancelled(_) => true, _ => false })
    holding.cancel()
    #assert(match awaitOutcome(holding) { Cancelled(_) => true, _ => false })
    #assert((await semaphore.withPermits<Int>(2, async (): Int => { 7 })) == 7)

    val mutex = AsyncMutex()
    #assert(match awaitOutcome(mutex.withLock<Unit>(async (): Unit => { throw Exception("failed under lock") })) {
        Failed(_) => true, _ => false,
    })
    #assert((await mutex.withLock<Int>(async (): Int => { 9 })) == 9)
}
''')
        result = subprocess.run([app], capture_output=True, timeout=8)
        self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_process_arguments_pipes_failure_and_limits(self):
        child = self.root / '子进程 🙂.py'
        child.write_text('''import os, sys
if sys.argv[1] == 'wait':
    import time
    time.sleep(60)
if sys.argv[1] == 'replace':
    assert os.getenv('LYRA_REPLACED') == 'only'
    assert os.getenv('LYRA_PARENT_ONLY') is None
    sys.exit(0)
assert os.getcwd() == sys.argv[4], (os.getcwd(), sys.argv[4])
assert sys.argv[2:4] == ['', '中🙂 ;$&'], sys.argv
sys.stdout.buffer.write(b'x' * 70000)
sys.stderr.buffer.write(b'y' * 80000)
sys.exit(19)
''', encoding='utf-8')
        app = self.build('''
import std.os.{EnvironmentVariable, ProcessEnvironment, ProcessOptions, args, environment, env, runProcess}

async fn main(): Unit {
    val params = match args() { Ok(value) => value, Err(error) => throw Exception(error.message()) }
    val argv = [params[0], params[1], "pipes", "", "中🙂 ;$&", params[2]]
    val cold = runProcess(argv, ProcessOptions(cwd: Some(params[2])))
    match await cold {
        Ok(child) => {
            #assert(child.exitCode == 19 && child.signal == None)
            #assert(child.stdout.size == 70000 && child.stdout[69999] == 120)
            #assert(child.stderr.size == 80000 && child.stderr[79999] == 121)
        },
        Err(_) => throw Exception("expected nonzero child result"),
    }
    #assert(env("LYRA_PARENT_ONLY").unwrap() == Some("parent"))
    var foundParent = false
    for item in environment().unwrap() {
        if item.name == "LYRA_PARENT_ONLY" && item.value == "parent" { foundParent = true }
    }
    #assert(foundParent)
    val replacement = ProcessEnvironment.Replace(FrozenList([EnvironmentVariable("LYRA_REPLACED", "only")]))
    #assert(match await runProcess([params[0], params[1], "replace"], ProcessOptions(environment: replacement)) {
        Ok(child) => child.exitCode == 0, _ => false,
    })
    #assert(match await runProcess(argv, ProcessOptions(maxOutputBytes: 65536, cwd: Some(params[2]))) { Err(OutputLimit) => true, _ => false })
    #assert(match await runProcess([params[0], params[1], "wait"], ProcessOptions(timeoutMs: 150)) { Err(Timeout) => true, _ => false })
    #assert(match await runProcess([]) { Err(Invalid) => true, _ => false })
    #assert(match await runProcess([params[2] + "/not-a-program"]) { Err(System(_)) => true, _ => false })
}
''')
        cwd = self.root / '工作 目录'
        cwd.mkdir()
        done = subprocess.run([app, sys.executable, child, cwd], env={**os.environ, 'LYRA_PARENT_ONLY': 'parent'},
                              capture_output=True, timeout=12)
        self.assertEqual((done.returncode, done.stdout), (0, b''), done.stderr.decode())

    def test_process_drains_output_while_writing_input_and_handles_early_close(self):
        child = self.root / 'pipe.py'
        child.write_text(r'''import sys
if sys.argv[1] == 'closed':
    sys.stdin.close()
    sys.exit(17)
sys.stdout.buffer.write(b'x' * 80000)
sys.stdout.flush()
sys.stderr.buffer.write(b'y' * 90000)
sys.stderr.flush()
assert sys.stdin.buffer.read() == '中\0🙂'.encode() * 32768
sys.stdout.buffer.write(b'OK')
''', encoding='utf-8')
        app = self.build(r'''
import std.os.{ProcessOptions, args, runProcess}

async fn main(): Unit {
    val params = match args() { Ok(value) => value, Err(problem) => throw Exception(problem.message()) }
    var input = "中\0🙂"
    for _ in 0..<15 { input += input }
    val options = ProcessOptions(stdin: input.toBytes())
    match await runProcess([params[0], params[1], "data"], options) {
        Ok(child) => {
            #assert(child.stdout.size == 80002 && child.stdout[80000] == 79 && child.stderr.size == 90000)
            #assert(child.exitCode == 0)
        },
        Err(_) => throw Exception("subprocess pipes did not complete"),
    }
    #assert(match await runProcess([params[0], params[1], "closed"], options) { Ok(child) => child.exitCode == 17, _ => false })
}
''')
        result = subprocess.run([app, sys.executable, child], capture_output=True, timeout=12)
        self.assertEqual((result.returncode, result.stdout), (0, b''), result.stderr.decode())

    def test_scoped_process_streams_and_child_environment(self):
        child = self.root / 'streamed.py'
        child.write_text('''import os, sys
assert os.getenv('LYRA_CHILD_ONLY') == 'after'
assert os.getenv('LYRA_CHILD_REMOVE') is None
sys.stdout.buffer.write(b'x' * 80000)
sys.stdout.flush()
sys.stderr.buffer.write(b'y' * 90000)
sys.stderr.flush()
assert sys.stdin.buffer.read() == b'ab\\x00' * 40000
sys.exit(23)
''', encoding='utf-8')
        app = self.build(r'''
import std.io.{ByteBuffer, ByteView, readExactAsync, writeAllAsync}
import std.os.{ChildOptions, ChildProcess, EnvironmentChange, ProcessEnvironment, ProcessError, args, env, withProcess}

async fn main(): Unit {
    val argv = args().unwrap()
    val configuration = ChildOptions(environment: ProcessEnvironment.Overlay(FrozenList([
        EnvironmentChange("LYRA_CHILD_ONLY", Some("before")),
        EnvironmentChange("LYRA_CHILD_ONLY", Some("after")),
        EnvironmentChange("LYRA_CHILD_REMOVE", None),
    ])))
    val result = await withProcess<Int>(argv, async (child: ChildProcess): Result<Int, ProcessError> => {
        val stdout = ByteBuffer(80000)
        val stderr = ByteBuffer(90000)
        val out = spawn readExactAsync(child.stdout, stdout.writable())
        val err = spawn readExactAsync(child.stderr, stderr.writable())
        var piece = b"ab\0"
        for _ in 0..<16 { piece += piece }
        val input = piece.slice(0..<120000)
        #assert((await writeAllAsync(child.stdin, ByteView.of(input))).isOk())
        #assert((await child.stdin.close()).isOk())
        #assert((await out).isOk() && (await err).isOk())
        #assert(stdout.view(79999, 80000).snapshot().unwrap() == b"x")
        #assert(stderr.view(89999, 90000).snapshot().unwrap() == b"y")
        val tail = ByteBuffer(1)
        #assert(match await child.stdout.readInto(tail.writable()) { End(0) => true, _ => false })
        Ok((await child.wait()).exitCode)
    }, configuration)
    #assert(result.unwrap() == 23)
    #assert(env("LYRA_CHILD_ONLY").unwrap() == None)
    #assert(env("LYRA_CHILD_REMOVE").unwrap() == Some("parent"))
}
''')
        result = subprocess.run([app, sys.executable, child], env={**os.environ, 'LYRA_CHILD_REMOVE': 'parent'},
                                capture_output=True, timeout=12)
        self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_isolated_process_and_pipeline_lifetimes(self):
        child = self.root / 'pipeline 🙂.py'
        child.write_text('''import os
from pathlib import Path
import subprocess
import sys
import time

mode = sys.argv[1]
if mode == "descendant":
    marker = Path(sys.argv[2])
    temporary = marker.with_suffix('.tmp')
    temporary.write_text(str(os.getpid()))
    temporary.replace(marker)
    time.sleep(15)
elif mode in ("tree", "wait-tree"):
    path = Path(sys.argv[2])
    subprocess.Popen([sys.executable, __file__, "descendant", path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    deadline = time.monotonic() + 5
    while not path.is_file():
        if time.monotonic() > deadline:
            raise RuntimeError("descendant did not start")
        time.sleep(0.01)
    sys.stdout.buffer.write(b"ready\\n")
    sys.stdout.flush()
    if mode == "wait-tree":
        time.sleep(15)
    sys.exit(41)
elif mode == "source":
    sys.stderr.write("source")
    sys.stdout.buffer.write(sys.stdin.buffer.read() + b"!")
    sys.exit(2)
elif mode == "sink":
    sys.stderr.write("sink")
    sys.stdout.buffer.write(sys.stdin.buffer.read().upper())
    sys.exit(3)
elif mode == "echo":
    while chunk := sys.stdin.buffer.read1(4096):
        sys.stdout.buffer.write(chunk)
        sys.stdout.flush()
''', encoding='utf-8')
        app = self.build('''
import std.io.{ByteBuffer, ByteView, readAllAsync, readExactAsync, writeAllAsync}
import std.os.{ChildOptions, ChildProcess, PipelineError, ProcessCommand, ProcessError, ProcessPipeline, args, withPipeline, withProcess}

async fn main(): Unit {
    val argv = args().unwrap()
    val tree = [argv[0], argv[1], "tree", argv[2]]
    val status = await withProcess<Int>(tree, async (child: ChildProcess): Result<Int, ProcessError> => {
        #assert((await readAllAsync(child.stdout, 128)).unwrap() == b"ready\\n")
        Ok((await child.wait()).exitCode)
    }, ChildOptions(isolated: true))
    #assert(status.unwrap() == 41)

    val source = ProcessCommand([argv[0], argv[1], "source"])
    val sink = ProcessCommand([argv[0], argv[1], "sink"])
    val result = await withPipeline<Int>([source, sink], async (pipe: ProcessPipeline): Result<Int, PipelineError> => {
        val output = spawn readAllAsync(pipe.stdout, 200000)
        val first = spawn readAllAsync(pipe.stderr[0], 16)
        val second = spawn readAllAsync(pipe.stderr[1], 16)
        var data = b"data"
        for repeat in 0..<15 { data += data }
        #assert((await writeAllAsync(pipe.stdin, ByteView.of(data))).isOk())
        #assert((await pipe.stdin.close()).isOk())
        val delivered = (await output).unwrap()
        #assert(delivered.size == 131073 && delivered.slice(0..<4) == b"DATA" && delivered[131072] == 33)
        #assert((await first).unwrap() == b"source" && (await second).unwrap() == b"sink")
        val statuses = (await pipe.wait())?
        #assert(statuses[0].exitCode == 2 && statuses[1].exitCode == 3)
        Ok(delivered.size)
    })
    #assert(result.unwrap() == 131073)

    val ready = Channel<Unit>(0)
    val waiting = ProcessCommand([argv[0], argv[1], "wait-tree", argv[3]])
    val relay = ProcessCommand([argv[0], argv[1], "echo"])
    val running = spawn withPipeline<Unit>([waiting, relay], async (pipe: ProcessPipeline): Result<Unit, PipelineError> => {
        val buffer = ByteBuffer(1)
        #assert((await readExactAsync(pipe.stdout, buffer.writable())).isOk())
        await ready.send({})
        await sleepMs(30000)
        Ok({})
    })
    val _ = await ready.receive()
    running.cancel()
    #assert(match awaitOutcome(running) { Cancelled(errors) => errors.size == 0, _ => false })

    val missing = ProcessCommand([argv[1] + ".missing"])
    #assert(match await withPipeline<Unit>([source, missing], async (_: ProcessPipeline): Result<Unit, PipelineError> => {
        throw Exception("callback requires all stages")
    }) { Err(Start(1, System(_))) => true, _ => false })
}
''')
        markers = [self.root / 'normal.pid', self.root / 'cancelled.pid']
        result = subprocess.run([app, sys.executable, child, *markers], capture_output=True, timeout=14)
        self.assertEqual(result.returncode, 0, result.stderr.decode())

        def alive(pid):
            if WINDOWS:
                kernel = ctypes.WinDLL('kernel32', use_last_error=True)
                kernel.OpenProcess.restype = ctypes.c_void_p
                kernel.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
                kernel.CloseHandle.argtypes = [ctypes.c_void_p]
                handle = kernel.OpenProcess(0x100000, 0, pid)
                if not handle:
                    return False
                try:
                    return kernel.WaitForSingleObject(handle, 0) == 258
                finally:
                    kernel.CloseHandle(handle)
            try:
                return Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()[0] != 'Z'
            except FileNotFoundError:
                return False

        for marker in markers:
            pid = int(marker.read_text())
            deadline = time.monotonic() + 2
            while alive(pid):
                self.assertLess(time.monotonic(), deadline, f'isolated descendant {pid} survived cleanup')
                time.sleep(0.01)

    def test_platform_and_cancelled_signal_subscription(self):
        platform = 'Windows' if WINDOWS else 'Linux'
        unsupported = 'Terminate' if WINDOWS else 'Break'
        app = self.build(f'''
import std.os.{{Platform, Signal, SignalError, architecture, platform, waitSignal}}

async fn main(): Unit {{
    #assert(platform() == Platform.{platform} && architecture == "x86_64")
    #assert(match await waitSignal(Signal.{unsupported}) {{ Err(SignalError.Unsupported) => true, _ => false }})
    val pending = spawn waitSignal(Signal.Interrupt)
    await sleepMs(10)
    pending.cancel()
    #assert(match awaitOutcome(pending) {{ Cancelled(errors) => errors.size == 0, _ => false }})
}}
''')
        result = subprocess.run([app], capture_output=True, timeout=8)
        self.assertEqual((result.returncode, result.stdout), (0, b''), result.stderr.decode())

    @unittest.skipIf(WINDOWS, 'SIGTERM is a Unix process signal')
    def test_wait_signal_observes_sigterm(self):
        app = self.build('''
import std.os.{Signal, waitSignal}

async fn main(): Unit {
    match await waitSignal(Signal.Terminate) {
        Ok(_) => print("stopping"),
        Err(_) => throw Exception("signal subscription failed"),
    }
}
''')
        with running([app]) as (process, output):
            status = Path(f'/proc/{process.pid}/status')
            deadline = time.monotonic() + 5
            while True:
                mask = next(line.split()[1] for line in status.read_text().splitlines() if line.startswith('SigCgt:'))
                if int(mask, 16) & (1 << (signal.SIGTERM - 1)):
                    break
                self.assertLess(time.monotonic(), deadline, 'SIGTERM watcher did not start')
                time.sleep(0.005)
            process.send_signal(signal.SIGTERM)
            self.assertEqual(output.line(timeout=5), b'stopping\n')
            self.assertEqual(process.wait(timeout=5), 0)

    def test_cancel_reaps_child_before_task_finishes(self):
        child = self.root / 'pending.py'
        child.write_text('''import os, pathlib, sys, time
marker = pathlib.Path(sys.argv[1])
temporary = marker.with_suffix('.tmp')
temporary.write_text(str(os.getpid()))
temporary.replace(marker)
time.sleep(60)
''', encoding='utf-8')
        app = self.build('''
import std.io.{readLine}
import std.os.{args}
import std.os.{runProcess}

async fn main(): Unit {
    val values = match args() { Ok(value) => value, Err(error) => throw Exception(error.message()) }
    val pending = spawn runProcess(values)
    val signal = await blocking { readLine() }
    #assert(match signal { Ok(Some("cancel")) => true, _ => false })
    pending.cancel()
    #assert(match awaitOutcome(pending) { Cancelled(_) => true, _ => false })
    print("reaped")
}
''')
        marker = self.root / 'pid'
        with running([app, sys.executable, child, marker], env={**os.environ, 'UV_THREADPOOL_SIZE': '2'}) as (process, output):
            deadline = time.monotonic() + 5
            while not marker.exists() and process.poll() is None and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertTrue(marker.exists(), 'child did not start')
            pid = int(marker.read_text())
            if WINDOWS:
                kernel = ctypes.WinDLL('kernel32', use_last_error=True)
                kernel.OpenProcess.restype = ctypes.c_void_p
                kernel.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
                kernel.CloseHandle.argtypes = [ctypes.c_void_p]
                handle = kernel.OpenProcess(0x00100000, False, pid)
                self.assertTrue(handle, ctypes.get_last_error())
                self.addCleanup(kernel.CloseHandle, handle)
            process.stdin.write(b'cancel\n')
            process.stdin.flush()
            self.assertEqual(output.line(timeout=5), b'reaped\n')
            if WINDOWS:
                self.assertEqual(kernel.WaitForSingleObject(handle, 0), 0)
            else:
                with self.assertRaises(ProcessLookupError):
                    os.kill(pid, 0)
            self.assertEqual(process.wait(timeout=5), 0, process.stderr.read().decode())

    def test_process_timeout_releases_queued_work_without_starting_the_child(self):
        marker = self.root / 'never-started'
        app = self.build('''
import std.io.{readLine}
import std.os.{ProcessOptions}
import std.os.{args}
import std.os.{runProcess}
import std.sync.{AtomicInt}

async fn main(): Unit {
    val entered = AtomicInt()
    val parked = spawn blocking {
        entered.store(1)
        val _ = readLine()
    }
    while entered.load() == 0 { await sleepMs(1) }
    val argv = match args() { Ok(values) => values, Err(error) => throw Exception(error.message()) }
    #assert(match await runProcess(argv, ProcessOptions(timeoutMs: 100)) { Err(Timeout) => true, _ => false })
    print("timed out while queued")
    await parked
}
''')
        with running([app, sys.executable, '-c', 'import pathlib, sys; pathlib.Path(sys.argv[1]).touch()', marker],
                     env={**os.environ, 'UV_THREADPOOL_SIZE': '1'}) as (process, output):
            self.assertEqual(output.line(timeout=5), b'timed out while queued\n')
            process.stdin.write(b'release\n')
            process.stdin.flush()
            self.assertEqual(process.wait(timeout=5), 0, process.stderr.read().decode())
            self.assertFalse(marker.exists())


if __name__ == '__main__':
    unittest.main()
