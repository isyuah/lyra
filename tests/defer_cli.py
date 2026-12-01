import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from platform_cli import executable


COMPILER = Path(sys.argv.pop(1)).resolve()


class Defers(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.package = Path(temp.name)
        (self.package / "src").mkdir()
        (self.package / "lyra.json").write_text('{"name":"test/cleanup","version":"1.0.0"}')
        self.source = self.package / "src/main.ly"

    def run_source(self, program, output):
        self.source.write_text(program, encoding="utf-8")
        for flags in ([], ["--release"]):
            with self.subTest(flags=flags):
                app = executable(self.package / "app")
                build = subprocess.run([COMPILER, "build", self.package, *flags, "-o", app], capture_output=True, timeout=30)
                self.assertEqual(build.returncode, 0, build.stderr.decode())
                run = subprocess.run([app], capture_output=True, timeout=10)
                self.assertEqual((run.returncode, run.stdout.decode(), run.stderr), (0, output, b""))

    def test_lexical_lifo_return_propagation_break_and_continue(self):
        self.run_source('''
fn choose(flag: Bool): Int {
    var number = 1
    defer print(number)
    defer { number += 2 }
    {
        defer print(8)
        if flag { return number }
        number = 4
    }
    number
}
fn source(): Result<Int,String> { Err("bad") }
fn propagate(): Result<Int,String> {
    defer print(30)
    { defer print(31); val value = source()?; print(value) }
    Ok(1)
}
fn main(): Unit {
    print(choose(true))
    print(choose(false))
    print(match propagate() { Ok(value) => "unexpected", Err(reason) => reason })
    var index = 0
    while index < 5 {
        index += 1
        val item = index
        defer print(item)
        if item == 1 { continue }
        if item == 3 { break }
        print(20)
    }
    print(90)
}
''', "8\n3\n1\n8\n6\n4\n31\n30\nbad\n1\n20\n2\n3\n90\n")

    def test_labeled_jumps_unwind_nested_blocks_to_the_target_loop(self):
        self.run_source('''fn main(): Unit {
    rows@ for row in 1..4 {
        defer print(100 + row)
        var current: Int? = Some(row)
        values@ while let Some(value) = current {
            defer print(200 + value)
            current = None
            try {
                defer print(300 + value)
                if value == 1 { continue@rows }
                if value == 3 { break@rows }
                continue@values
            } catch { print(0) }
        }
        print(400 + row)
    }
    print(999)
}''', "301\n201\n101\n302\n202\n402\n102\n303\n203\n103\n999\n")

    def test_worker_cleanup_and_async_resource_scope(self):
        self.run_source('''import std.task.{ResourceScope, withResources}
class Label(val text: String)
async fn collect(): Unit { gcCollect() }
async fn started(): Unit { print(23) }
async fn quit(): Unit {
    defer print(24)
    spawn started();
}
async fn scoped(): Int {
    await withResources<Int>(async (scope: ResourceScope): Int => {
        await blocking {
            val value = scope.adopt(73, async (number: Int): Unit => { print(number) })
            defer print("worker ended")
            value
        }
    })
}
async fn main(): Unit {
    {
        val label = Label("held" + " across GC")
        defer print(label.text)
        await collect()
    }
    val job = scoped()
    #assert(await job == 73 && await job == 73)
    await quit()
    print(25)
}
''', "held across GC\nworker ended\n73\n23\n24\n25\n")

    def test_cleanup_cannot_suspend(self):
        for program, effect in (
            ("async fn main(): Unit { defer { await main(); } }", "await"),
            ("async fn main(): Unit { defer { spawn main(); } }", "spawn"),
            ("fn stop(job: Task<Int>): Unit { job.cancel() }\nfn main(): Unit {}", "cancel"),
            ("async fn main(): Unit { val job = main(); defer job.cancel() }", "cancel"),
            ("async fn main(): Unit { val job = main(); await blocking { job.cancel() } }", "cancel"),
        ):
            self.source.write_text(program)
            run = subprocess.run([COMPILER, "check", self.package, "--diagnostics=json"], capture_output=True, timeout=10)
            self.assertNotEqual(run.returncode, 0)
            item, = json.loads(run.stderr)
            self.assertEqual((item["code"], item["range"]["start"]["offset"]), ("LYT0008", program.index(effect)))

    def test_explicit_cancel_runs_cleanup_and_does_not_cancel_siblings(self):
        self.run_source('''
async fn leaf(): Unit { print(99) }
async fn victim(): Unit {
    defer print(7)
    await leaf()
    print(98)
}
async fn cancelTask(target: Task<Unit>): Unit {
    target.cancel()
    target.cancel()
    print(6)
}
async fn sibling(): Unit { print(5) }
async fn main(): Unit {
    val neverStarted = leaf()
    neverStarted.cancel()
    spawn neverStarted;
    val child = spawn victim()
    spawn cancelTask(child);
    spawn sibling();
}
''', "6\n5\n7\n")


if __name__ == "__main__":
    unittest.main()
