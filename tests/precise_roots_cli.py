import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from platform_cli import executable


COMPILER = Path(sys.argv.pop(1)).resolve()
CHECKPOINT = '''
extern fn lyraTestGcDecoy(): UInt64;
extern fn lyraTestGcTrace(address: UInt64): Int;

async fn checkpoint(address: UInt64): Int {
    val reachable = lyraTestGcTrace(address)
    gcCollect()
    reachable
}
'''


class PreciseRoots(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory(prefix='lyra-precise-roots-')
        self.addCleanup(workspace.cleanup)
        self.package = Path(workspace.name)
        (self.package / 'src').mkdir()
        (self.package / 'lyra.json').write_text('{"name":"test/preciseroots","version":"1.0.0"}', encoding='utf-8')
        self.environment = {**os.environ, 'LYRA_CACHE': str(self.package / 'cache')}

    def run_source(self, program, lines=(), rejection=None):
        (self.package / 'src/main.ly').write_text(program + CHECKPOINT, encoding='utf-8')
        for mode in ([], ['--release'], ['--release', '--debug-info']):
            with self.subTest(mode=mode):
                app = executable(self.package / 'probe')
                built = subprocess.run([COMPILER, 'build', self.package, *mode, '-o', app], env=self.environment,
                                       text=True, encoding='utf-8', capture_output=True, timeout=30)
                self.assertEqual(built.returncode, 0, built.stderr)
                ran = subprocess.run([app], env=self.environment, text=True, encoding='utf-8', capture_output=True, timeout=15)
                self.assertEqual(ran.returncode, int(rejection is not None), ran.stderr)
                self.assertEqual(ran.stdout.splitlines(), list(lines))
                if rejection is None:
                    self.assertEqual(ran.stderr, '')
                else:
                    self.assertIn('Lyra precise roots: ' + rejection, ran.stderr)

    def test_synchronous_calls_trace_live_slots_and_temporaries(self):
        self.run_source('''
class Cell(val number: Int)
fn visit(address: UInt64): Int {
    val local = Cell(10)
    val reachable = lyraTestGcTrace(address)
    local.number + reachable
}
fn add(item: Cell, amount: Int): Int { item.number + amount }
fn middle(address: UInt64): Int {
    val held = Cell(20)
    val dead = Cell(100)
    add(Cell(9), visit(address)) + held.number
}
fn main(): Unit {
    val address = lyraTestGcDecoy()
    print(middle(address))
    print(lyraTestGcTrace(address))
    print(address != 0)
}
''', ['42', '0', 'true'])

    def test_writable_argument_and_result_register_the_actual_slots(self):
        self.run_source('''
class Cell(val number: Int, val next: Cell?)
struct Packet(val cell: Cell, val left: Int, val right: Int)
fn replace(ref item: Cell, address: UInt64): Int {
    item = Cell(42, Some(Cell(10, None)))
    lyraTestGcTrace(address)
}
fn result(address: UInt64): Packet {
    defer { print(lyraTestGcTrace(address)) }
    Packet(Cell(42, Some(Cell(10, None))), 0, 0)
}
fn main(): Unit {
    val address = lyraTestGcDecoy()
    var item = Cell(-1, None)
    print(replace(ref item, address))
    print(item.number)
    val make: (UInt64) -> Packet = result
    val packet = make(address)
    print(packet.cell.number)
}
''', ['2', '42', '2', '42'])

    def test_spilled_closure_reaches_captured_classes_but_not_integer_decoy(self):
        program = '''
class Cell(val number: Int)
class Holder(val tag: Bool, val cell: Cell)
fn capture(number: Int): () -> Int {
    val held = Holder(true, Cell(number))
    () => { held.cell.number }
}
fn addReachable(read: () -> Int, reachable: Int): Int { read() + reachable }
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val value = addReachable(CHOSEN_CLOSURE, await checkpoint(address))
    print(value)
    print(address != 0)
}
'''
        for expression in ('capture(40)', 'if address != 0 { capture(40) } else { capture(0) }'):
            with self.subTest(expression=expression):
                self.run_source(program.replace('CHOSEN_CLOSURE', expression), ['42', 'true'])

    def test_described_local_uses_offsets_inside_optional_struct(self):
        self.run_source('''
class Cell(val number: Int)
struct Envelope(val address: UInt64, val cell: Cell)
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val held: Envelope? = Some(Envelope(address, Cell(41)))
    val reachable = await checkpoint(address)
    match held {
        Some(item) => { print(item.cell.number + reachable); print(item.address == address) },
        None => print(false),
    }
}
''', ['42', 'true'])

    def test_unmanaged_pointer_across_await_is_not_a_root(self):
        self.run_source('''
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val native = unsafe {
        val buffer = CPtr.alloc(8)
        defer buffer.free()
        buffer.writeUInt64(0, address)
        buffer.readCPtr(0)
    }
    print(await checkpoint(address))
    print(native.isNull())
}
''', ['0', 'false'])

    def test_list_reaches_boxed_enums_but_not_removed_elements(self):
        self.run_source('''
class Cell(val number: Int)
enum Item { Word(UInt64), Pair(Cell, Cell) }
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val list: List<Any> = [Item.Word(address), Item.Pair(Cell(11), Cell(12)), Cell(13)]
    list.removeAt(2);
    print(await checkpoint(address))
    print(list.size)
}
''', ['2', '2'])

    def test_sdk_handles_keep_json_and_toml_trees_live(self):
        self.run_source('''
import std.json.{parseJson}
import std.toml.{parseToml}
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val json = parseJson("{\\"nodes\\":[{\\"number\\":19}]}").unwrap()
    val toml = parseToml("[node]\\nnumber = 23").unwrap()
    print(await checkpoint(address))
    print(json.field("nodes").item(0).field("number").readInt("number").unwrap() +
        toml.field("node").field("number").readInt("number").unwrap())
}
''', ['0', '42'])

    def test_channel_waits_and_blocking_results_retain_payloads(self):
        self.run_source('''
class Cell(val number: Int)
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val channel = Channel<Cell>(1)
    val sending = channel.send(Cell(20))
    print(lyraTestGcTrace(address))
    await sending
    val worker = blocking { Cell(22) }
    await worker;
    val reachable = await checkpoint(address)
    print((await channel.receive()).unwrap().number + (await worker).number)
    print(reachable)
}
''', ['1', '42', '2'])

    def test_each_resume_point_has_its_own_live_slots(self):
        self.run_source('''
class Cell(val number: Int)
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val native = CPtr.nullPtr()
    print(native.isNull())
    val held = Cell(41)
    val first = await checkpoint(address)
    print(held.number + first)
    print(lyraTestGcTrace(address))
    print(await checkpoint(address))
}
''', ['true', '42', '0', '0'])

    def test_one_trace_combines_sync_running_and_suspended_roots(self):
        self.run_source('''
class Cell(val number: Int)
fn traceHere(address: UInt64): Int {
    val synchronous = Cell(10)
    val reachable = lyraTestGcTrace(address)
    synchronous.number + reachable
}
async fn child(address: UInt64): Int {
    val running = Cell(20)
    val subtotal = traceHere(address)
    running.number + subtotal
}
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val suspended = Cell(9)
    val subtotal = await child(address)
    print(suspended.number + subtotal)
}
''', ['42'])

    def test_addresses_across_await_keep_the_evaluated_receiver(self):
        self.run_source('''
struct Counter(var number: Int)
class Cell(val tag: Bool, var counter: Counter)
fn increment(ref target: Int, amount: Int): Unit { target += amount }
async fn replace(address: UInt64, change: () -> Unit): Int {
    change()
    lyraTestGcTrace(address)
}
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val original = Cell(true, Counter(40))
    var current = original
    var evaluations = 0
    val choose = () => { evaluations += 1; current }
    val change = () => { current = Cell(false, Counter(90)) }
    choose().counter.number += await replace(address, change)
    print(original.counter.number)
    print(current.counter.number)
    print(evaluations)
    var local = Counter(39)
    increment(ref local.number, await checkpoint(address))
    print(local.number)
    var captured = Counter(42)
    val read = () => { captured.number }
    captured.number += await checkpoint(address)
    print(read())
}
''', ['42', '90', '1', '39', '42'])

    def test_cold_parameters_and_completed_results(self):
        self.run_source('''
class Cell(val number: Int)
async fn take(item: Cell): Cell { item }
async fn observe(address: UInt64): Unit { print(lyraTestGcTrace(address)) }
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val job = take(Cell(42))
    print(lyraTestGcTrace(address))
    spawn job;
    spawn observe(address);
    print((await job).number)
    print(lyraTestGcTrace(address))
}
''', ['1', '1', '42', '0'])

    def test_joining_task_keeps_only_cleanup_roots(self):
        self.run_source('''
class Cell(val number: Int)
async fn report(address: UInt64): Unit { print(lyraTestGcTrace(address)) }
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val held = Cell(42)
    defer print(held.number)
    val discarded = Cell(10)
    val reachable = await checkpoint(address)
    print(discarded.number + reachable)
    spawn report(address);
}
''', ['12', '1', '42'])

    def test_cancelled_await_does_not_keep_the_normal_continuation_in_cleanup(self):
        self.run_source('''
class Cell(val number: Int)
async fn skipped(): Unit {}
async fn interrupted(address: UInt64, target: Task<Unit>): Int {
    val held = Cell(41)
    defer {
        val reachable = lyraTestGcTrace(address)
        print(held.number + reachable)
    }
    val discarded = Cell(10)
    await target
    discarded.number
}
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val target = skipped()
    target.cancel()
    awaitOutcome(target)
    awaitOutcome(interrupted(address, target));
}
''', ['42'])


if __name__ == '__main__':
    unittest.main()
