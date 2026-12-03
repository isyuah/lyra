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
        self.write(file, 'struct Item([cfg(unix)] val onlyHere: Int = 0)\nfn main(): Unit { print(Item().onlyHere) }')
        error, = json.loads(self.cli('check', '--target', 'windows-x64', '--diagnostics=json', ok=False).stderr)
        self.assertIn('unix', error['notes'][0]['message'])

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

    def test_conditional_derive_and_decorator_see_only_active_fields(self):
        self.write(self.app / 'src/main.ly', '''[cfgAttr(telemetry, #derive(Json, export jsonCodec))]
pub struct Model(
    [cfgAttr(telemetry, [jsonName("id")])] pub val number: Int,
    [cfg(windows)] pub val platform: String = "win",
    [cfg(unix)] pub val platform: String = "linux",
    [cfg(false)] pub val removed: Unknown,
)
[cfgAttr(telemetry, @trace)]
fn demo(): Unit {
    #if(telemetry) { print(Model.jsonCodec().encode(Model(7))) }
    else { print(Model(7).number) }
}
fn main(): Unit { demo() }
''')
        active = ['--cfg', 'telemetry=true']
        self.cli('check', '--target', 'linux-arm64', *active)
        platform = 'win' if HOST_TARGET == 'windows-x64' else 'linux'
        self.assertEqual(self.cli('run', *active).stdout.splitlines(), ['trace: demo', f'{{"id":7,"platform":"{platform}"}}'])
        self.assertEqual(self.cli('run').stdout.strip(), '7')

    def test_active_tests_and_embed_validation(self):
        self.write(self.app / 'src/main.ly', '''[cfg(false)] const hidden: Bytes = #embed("missing.txt")
const asset: String = #if(unix) { #embed("hello.txt") } else { "windows" }
pub const UnderTest: Bool = #cfg(test)
fn main(): Unit { print(asset) }
''')
        self.cli('check', '--target', 'windows-x64')
        self.write(self.app / 'hello.txt', 'unix')
        self.write(self.app / 'tests/unix.ly', '''import self.{UnderTest}
[cfg(all(unix, test))] fn main(): Unit { print(UnderTest) }
''')
        self.assertEqual(self.cli('test', '--list', '--target', 'windows-x64').stdout, '')
        self.assertEqual(self.cli('test', '--list', '--target', 'linux-arm64').stdout, 'tests/unix.ly\n')
        self.cli('check', '--test', 'tests/unix.ly', '--target', 'linux-arm64', '--release')
        self.cli('check', '--test', 'tests/unix.ly', '--target', 'windows-x64', ok=False)
        self.write(self.app / 'tests/windows.ly', '''import self.{UnderTest}
[cfg(all(windows, test))] fn main(): Unit { print(UnderTest) }
''')
        name = 'windows' if HOST_TARGET == 'windows-x64' else 'unix'
        listed, = json.loads(self.cli('test', '--list', '--format=json').stdout)['tests']
        actual, = json.loads(self.cli('test', '--format=json').stdout)['tests']
        self.assertEqual(listed['id'], f'tests/{name}.ly')
        self.assertEqual((actual['id'], actual['stdout'], actual['status']), (listed['id'], 'true\n', 'passed'))

    def test_native_sections_and_assets_follow_a_b_a_switches(self):
        self.manifest(self.app, 'test/app', cfg={'alter': False}, native={'when': [
            {'cfg': 'not(alter)', 'sources': ['native/base.c'], 'headers': ['native/value.h']},
            {'cfg': 'alter', 'sources': ['native/changed.c']},
            {'cfg': 'alter', 'sources': ['native/changed.c']},
            {'cfg': 'false', 'sources': ['native/missing.c']},
        ]})
        self.write(self.app / 'native/base.c', '#include "value.h"\nint example(void) { return VALUE; }\n')
        self.write(self.app / 'native/value.h', '#define VALUE 11\n')
        self.write(self.app / 'native/changed.c', 'int example(void) { return 22; }\n')
        self.write(self.app / 'base.txt', 'base')
        self.write(self.app / 'changed.txt', 'changed')
        self.write(self.app / 'src/main.ly', '''extern fn example(): Int32;
[cfg(not(alter))] const asset: String = #embed("base.txt")
[cfg(alter)] const asset: String = #embed("changed.txt")
fn main(): Unit { print(example()); print(asset) }
''')
        alter = ['--cfg', 'alter=true']
        for args, expected, reuse in (([], ['11', 'base'], False), (alter, ['22', 'changed'], False),
                                      (['--cfg', 'alter=false'], ['11', 'base'], True)):
            stats = json.loads(self.cli('check', '--timings', *args).stdout)
            self.assertEqual(stats['reusedBodies'] > 0, reuse)
            self.cli('check', '--no-incremental', *args)
            self.assertEqual(self.cli('run', '--release', *args).stdout.splitlines(), expected)
        self.write(self.app / 'native/value.h', '#define VALUE 33\n')
        self.write(self.app / 'base.txt', 'new')
        self.assertEqual(self.cli('run', '--release').stdout.splitlines(), ['33', 'new'])

    def test_publication_carries_resources_for_possible_configurations(self):
        self.write(self.app / 'src/main.ly', '''[cfg(all(telemetry, not(telemetry)))] const impossible: Bytes = #embed("absent.txt")
[cfg(all(windows, telemetry))] const windowsAsset: Bytes = #embed("windows.txt")
const linuxAsset: Bytes = #if(unix) { #embed("linux.txt") } else #if(false) { #embed("absent.txt") } else { b"" }
fn main(): Unit {}
''')
        self.write(self.app / 'windows.txt', 'WINDOWS-RESOURCE')
        self.write(self.app / 'linux.txt', 'LINUX-RESOURCE')
        package = self.root / 'test.lypkg'
        self.cli('pack', '-o', package)
        content = package.read_bytes()
        self.assertIn(b'WINDOWS-RESOURCE', content)
        self.assertIn(b'LINUX-RESOURCE', content)

    def test_build_and_expansion_cache_revalidate_only_used_macro_inputs(self):
        self.manifest(self.app, 'test/app', cfg={'readFile': False}, macroInputs={'value': {'number': 'inputs/number.txt'}})
        self.write(self.app / 'src/.expressions/value.ly', '''fn value(target: String, argument: String): Syntax {
    #if(readFile) { syntaxCode(macroInput("number")) } else { syntaxCode("0") }
}''')
        self.write(self.app / 'src/main.ly', 'fn main(): Unit { print(#value()) }')
        self.write(self.app / 'inputs/number.txt', '11')
        active = ['--cfg', 'readFile=true']
        self.assertEqual(self.cli('run', *active).stdout.strip(), '11')
        self.write(self.app / 'inputs/number.txt', '22')
        self.assertEqual(self.cli('run', *active).stdout.strip(), '22')
        self.assertEqual(self.cli('run').stdout.strip(), '0')
        (self.app / 'inputs/number.txt').unlink()
        self.assertIn('已复用构建产物', self.cli('build').stderr)
        self.assertIn('LYM0002', self.cli('run', *active, ok=False).stderr)

    def test_release_coverage_omits_inactive_lines_and_functions(self):
        self.write(self.app / 'src/branch.ly', '''[cfg(false)] fn absentFromBinary(): Int { 100 }
fn activeFunction(): Int { 42 }
pub fn covered(): Int {
    #if(true) {
        activeFunction()
    } else {
        absentFromBinary()
    }
}
fn main(): Unit {}
''')
        self.write(self.app / 'tests/coverage.ly', '''import self.{covered}
fn main(): Unit { print(covered()) }
''')
        report = self.root / 'coverage.info'
        result, = json.loads(self.cli('test', '--format=json', '--release', '--debug-info', '--coverage', report).stdout)['tests']
        self.assertEqual((result['status'], result['stdout']), ('passed', '42\n'))
        body, = [item for item in report.read_text(encoding='utf-8').split('end_of_record') if '/branch.ly' in item]
        lines = {int(line[3:].split(',')[0]) for line in body.splitlines() if line.startswith('DA:')}
        self.assertIn(5, lines)
        self.assertTrue({1, 7}.isdisjoint(lines))
        binary = self.app / 'build/test/coverage/release' / ('coverage.exe' if os.name == 'nt' else 'coverage')
        symbols = b''.join(file.read_bytes() for file in binary.parent.glob('coverage*.pdb')) if os.name == 'nt' else binary.read_bytes()
        self.assertIn(b'activeFunction', symbols)
        self.assertNotIn(b'absentFromBinary', symbols)

    def test_workspace_overrides_resolve_to_a_single_package_identity(self):
        self.write(self.root / 'lyra.json', '{"workspace":{"members":["app"]}}')
        self.write(self.app / 'src/main.ly', '''fn main(): Unit {
    #if(not(telemetry)) { bad() }
}
''')

        def check(*args):
            return subprocess.run([COMPILER, 'check', self.root, *args], capture_output=True, text=True,
                                  encoding='utf-8', timeout=45, env=self.env)

        single = check('--cfg', 'telemetry=true')
        self.assertEqual(single.returncode, 0, single.stderr)
        self.manifest(self.root / 'lib', 'test/lib', kind='lib')
        self.write(self.root / 'lib/src/lib.ly', 'pub fn extra(): Int { 3 }')
        self.write(self.root / 'lyra.json', '{"workspace":{"members":["app","lib"]}}')
        self.assertNotEqual(check('--cfg', 'telemetry=true').returncode, 0)
        qualified = check('--cfg', 'test/app:telemetry=true')
        self.assertEqual(qualified.returncode, 0, qualified.stderr)
        self.assertNotEqual(check('--cfg', 'test/app:telemetry=true', '--cfg', 'test/app:telemetry=false').returncode, 0)


if __name__ == '__main__':
    unittest.main()
