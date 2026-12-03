import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()
HOST_TARGET = 'windows-x64' if os.name == 'nt' else 'linux-arm64' if os.uname().machine == 'aarch64' else 'linux-x64'


class Configuration(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.app = self.root / 'app'
        self.manifest(self.app, 'test/app', cfg={'telemetry': False, 'backend': {'values': ['auto', 'epoll'], 'default': 'auto'}})
        self.env = {**os.environ, 'LYRA_CACHE': str(self.root / 'cache')}

    def write(self, file, content):
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(content, encoding='utf-8')

    def manifest(self, root, name, **fields):
        self.write(root / 'lyra.json', json.dumps({'name': name, 'version': '0.1.0', **fields}))

    def cli(self, command, *args, ok=True):
        result = subprocess.run([COMPILER, command, self.app, *args], capture_output=True, text=True,
                                encoding='utf-8', timeout=45, env=self.env)
        self.assertEqual(result.returncode == 0, ok, result.stderr)
        return result

    def test_prunes_imports_members_and_control_flow(self):
        self.write(self.app / 'src/win/impl.ly', 'pub fn value(): Int { 2 }')
        self.write(self.app / 'src/unix/impl.ly', 'pub fn value(): Int { 3 }')
        self.write(self.app / 'src/main.ly', '''[cfg(windows)] import self.win.{value}
[cfg(unix)] import self.unix.{value}
[cfg(windows)] extern fn getValue(): Int32;
[cfg(unix)] extern fn getValue(flag: Bool): Int;
[cfg(false)] import missing.module

class Item {
    [cfg(windows)] val width: Int = 2
    [cfg(unix)] val width: Int = 3
    pub val total: Int = width + 5
    [cfg(windows)] pub init() {}
    [cfg(unix)] pub init() {}
}

enum Choice {
    [cfg(windows)] Win,
    [cfg(unix)] Unix,
}

fn read(choice: Choice): Int {
    match choice {
        [cfg(windows)] Win => 2,
        [cfg(unix)] Unix => 3,
    }
}

const answer: Int = #if(windows) { 2 } else #if(unix) { 3 } else { getValue() }
const isWindows: Bool = (#cfg(target_env = "msvc"))

fn main(): Unit {
    [cfg(false)] val gone = missingName()
    #if(false) { missingMacro() }
    val choice = #if(windows) { Choice.Win } else { Choice.Unix }
    [cfg(windows)] val tail = 2
    [cfg(unix)] val tail = 3
    print(Item().total + read(choice) + answer + value() + tail)
    print(isWindows)
}
''')
        for target in ('windows-x64', 'linux-x64', 'linux-arm64'):
            self.cli('check', '--target', target)
        lines = ['15', 'true'] if HOST_TARGET == 'windows-x64' else ['20', 'false']
        self.assertEqual(self.cli('run').stdout.splitlines(), lines)

    def test_validates_inactive_conditions_and_preserves_runtime_if(self):
        file = self.app / 'src/main.ly'
        self.write(file, '''[cfg(false)] fn hidden(): Unit {
    val flag: Bool = #cfg(any(true, target_arch = "x86"))
}
fn main(): Unit {}
''')
        error, = json.loads(self.cli('check', '--target', 'linux-arm64', '--diagnostics=json', ok=False).stderr)
        self.assertEqual(error['code'], 'LYCFG0001')
        self.assertIn('x86', error['message'])
        self.assertIn('linux-arm64', error['actual'])

        self.write(file, 'fn main(): Unit { if #cfg(true) {} else { missing() } }')
        self.assertIn('LYN0001', self.cli('check', ok=False).stderr)
        self.write(file, 'fn main(): Unit { #if(true) {} else { val invalid = ; } }')
        self.assertIn('LYP0001', self.cli('check', ok=False).stderr)
        self.write(file, 'fn read(): Int { #if(true) { 1 } }\nfn main(): Unit {}')
        self.assertIn('LYCFG0002', self.cli('check', ok=False).stderr)
        self.write(file, '[cfg(false)] fn off(): Int { 2 }\nfn main(): Unit { print(off()) }')
        error, = json.loads(self.cli('check', '--diagnostics=json', ok=False).stderr)
        self.assertEqual(error['code'], 'LYN0001')
        self.assertIn('false', error['notes'][0]['message'])

    def test_macro_body_and_output_use_their_own_package_configuration(self):
        dependency = self.root / 'dependency'
        self.manifest(dependency, 'test/dependency', kind='lib', cfg={'telemetry': True})
        self.write(dependency / 'src/.macros/make.ly', '''pub fn make(target: String, argument: String): Syntax {
    #if(telemetry) { syntaxCode("pub fn compiled(): Bool { #cfg(telemetry) }") }
    else { syntaxCode("pub fn compiled(): Bool { #cfg(not(telemetry)) }") }
}''')
        self.manifest(self.app, 'test/app', cfg={'telemetry': False}, dependencies={
            'dep': {'name': 'test/dependency', 'version': '^0.1.0', 'path': '../dependency'},
        })
        self.write(self.app / 'src/main.ly', '''import macro dep.make
[cfgAttr(true, [cfgAttr(true, #make(export compiled))])]
struct Model(pub val x: Int)
fn main(): Unit { print(compiled()) }
''')
        self.assertEqual(self.cli('run').stdout.strip(), 'false')
        self.assertEqual(self.cli('run', '--cfg', 'test/dependency:telemetry=false').stdout.strip(), 'true')
        self.assertEqual(self.cli('run').stdout.strip(), 'false')

    def test_active_tests_and_embed_validation(self):
        self.write(self.app / 'src/main.ly', '''[cfg(false)] const hidden: Bytes = #embed("missing.txt")
pub const UnderTest: Bool = #cfg(test)
fn main(): Unit {}
''')
        self.write(self.app / 'tests/unix.ly', '''import self.{UnderTest}
[cfg(all(unix, test))] fn main(): Unit { print(UnderTest) }
''')
        self.assertEqual(self.cli('test', '--list', '--target', 'windows-x64').stdout, '')
        self.assertEqual(self.cli('test', '--list', '--target', 'linux-arm64').stdout, 'tests/unix.ly\n')
        self.cli('check', '--test', 'tests/unix.ly', '--target', 'linux-arm64', '--release')
        self.cli('check', '--test', 'tests/unix.ly', '--target', 'windows-x64', ok=False)


if __name__ == '__main__':
    unittest.main()
