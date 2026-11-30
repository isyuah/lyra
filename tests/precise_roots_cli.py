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
extern fn lyraTestGcTraceSuspended(address: UInt64): Int;

async fn checkpoint(address: UInt64): Int {
    val reachable = lyraTestGcTraceSuspended(address)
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
        (self.package / 'lyra.json5').write_text('{name:"test/preciseRoots",version:"1.0.0"}', encoding='utf-8')
        self.environment = {**os.environ, 'LYRA_CACHE': str(self.package / 'cache')}

    def run_source(self, program, lines=(), rejection=None):
        (self.package / 'src/main.ly').write_text(CHECKPOINT + program, encoding='utf-8')
        for mode in ([], ['--release']):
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

    def test_opaque_foreign_pointer_layout_fails_closed(self):
        self.run_source('''
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val native = CPtr.nullPtr()
    await checkpoint(address)
    print(native.isNull())
}
''', rejection='unsupported object layout')

    def test_unregistered_runtime_object_fails_closed(self):
        self.run_source('''
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val list = [1, 2, 3]
    await checkpoint(address)
    print(list.size)
}
''', rejection='unregistered object layout')

    def test_unclassified_interior_address_across_await_fails_closed(self):
        self.run_source('''
class Cell(val tag: Bool, var number: Int)
async fn main(): Unit {
    val address = lyraTestGcDecoy()
    val held = Cell(true, 42)
    held.number += await checkpoint(address)
    print(held.number)
}
''', rejection='unsupported object layout')


if __name__ == '__main__':
    unittest.main()
