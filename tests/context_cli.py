import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from platform_cli import executable, running


COMPILER = Path(sys.argv.pop(1)).resolve()


class TaskContext(unittest.TestCase):
    def test_task_local_signature_is_shared_by_calls_constraints_and_dyn(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'src/main.ly').write_text('''
trait Reader { fn get(): Option<Int> }
fn read<T: Reader>(key: T): Int { key.get() ?? -1 }
async fn inspect(key: TaskLocal<Int>): Unit {
    val dynamic = key as dyn Reader
    print(key.get() ?? -1)
    print(read(key))
    print(dynamic.get() ?? -1)
}
async fn main(): Unit {
    val key = TaskLocal<Int>()
    await withLocal(key, 42, inspect(key))
}
''', encoding='utf-8')
            result = subprocess.run([COMPILER, 'run', root], capture_output=True, timeout=30)
            self.assertEqual((result.returncode, result.stdout, result.stderr), (0, b'42\n42\n42\n', b''))

    def test_activation_scopes_worker_and_waiter_deadline(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/context","version":"1.0.0"}')
            (root / 'src/main.ly').write_text('''
import std.io.{readLine}
import std.task.{trace}
import std.task.{remainingMs}
import std.task.{withTrace}
import std.task.{withTimeout}

async fn inspect(): String {
    val first = trace()
    val worker = await blocking { gcCollect(); trace() }
    #assert(trace() == first && worker == first, "worker or resumption lost trace")
    first
}
async fn shouldNotStart(): Unit { print("expired body ran") }
async fn deadlineGroup(live: Task<String>): Unit {
    spawn withTimeout(2, live);
    spawn withTimeout(0, shouldNotStart());
}
async fn main(): Unit {
    val cold = inspect()
    #assert(trace() == "" && remainingMs() == -1, "root context")
    #assert(await withTrace("B", cold) == "B", "context at activation")
    #assert(trace() == "" && await withTrace("C", cold) == "B", "waiter changed terminal result")
    val live = spawn withTrace("owner", blocking {
        val signal = readLine()
        #assert(match signal { Ok(Some(_)) => true, _ => false }, "read gate")
        trace()
    })
    await deadlineGroup(live)
    print("deadline joined")
    #assert(await live == "owner", "waiter changed ownership")
    print("done")
}
''')
            for mode in ([], ['--release']):
                with self.subTest(mode=mode):
                    app = executable(root / 'app')
                    built = subprocess.run([COMPILER, 'build', root, *mode, '-o', app], capture_output=True, timeout=30)
                    self.assertEqual(built.returncode, 0, built.stderr.decode())
                    with running([app], cwd=root, env={**os.environ, 'UV_THREADPOOL_SIZE': '1'}) as (process, output):
                        self.assertEqual(output.line(), b'deadline joined\n')
                        process.stdin.write(b'release\n')
                        process.stdin.flush()
                        self.assertEqual(process.wait(timeout=10), 0)
                        self.assertEqual((output.remaining(), process.stderr.read()), (b'done\n', b''))


if __name__ == '__main__':
    unittest.main()
