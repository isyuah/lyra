import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from platform_cli import executable


COMPILER = Path(sys.argv.pop(1)).resolve()


class Embed(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.env = {**os.environ, 'LYRA_CACHE': str(self.root / 'cache')}

    def package(self, folder, name, code, **manifest):
        package = self.root / folder
        (package / 'src').mkdir(parents=True)
        (package / 'lyra.json').write_text(json.dumps(dict(name=name, version='1.0.0', **manifest)), encoding='utf-8')
        (package / 'src/main.ly').write_text(code, encoding='utf-8')
        return package

    def cli(self, *args, ok=True):
        result = subprocess.run([COMPILER, *args], env=self.env, capture_output=True, text=True, encoding='utf-8', timeout=60)
        self.assertEqual(result.returncode == 0, ok, result.stdout + result.stderr)
        return result

    def test_constants_read_only_tree_and_build_cache(self):
        app = self.package('app', 'test/embed', r'''import std.fs.{EmbeddedFileSystem, FileKind, FileSystem, readFrom}
import std.io.{ByteBuffer, readExact}

const Binary: Bytes = #embed("raw.bin")
const Large: Bytes = #embed("large.bin")
const BinaryMatches: Bool = Binary == b"\x00\xff"
const Assets: EmbeddedFileSystem = #embed("frontend/dist", include: ["**/*.txt", "empty/**"], exclude: ["ignored"])
const Everything: EmbeddedFileSystem = #embed("frontend/dist", exclude: ["ignored"])

fn main(): Unit { verify().unwrap() }
fn verify(): Result<Unit, Error> {
    const Label: String = #embed("label.txt")
    #assert(Label == "页面")
    #assert(BinaryMatches && Large.size == 1200000)
    #assert((Assets.stat(".")?).unwrap().kind == FileKind.Directory)
    #assert((Assets.readDir("empty")?).size == 0)
    #assert(Assets.stat("app/bundle.map")? == None && Assets.stat("ignored/secret.txt")? == None)
    val first = Assets.openRead("app/index.txt")?
    defer first.close()
    val second = Assets.openRead("app/index.txt")?
    defer second.close()
    val buffer = ByteBuffer(1)
    readExact(first, buffer.writable())?
    val initial = buffer.view().snapshot()?
    readExact(second, buffer.writable())?
    #assert(buffer.view().snapshot()? == initial)
    val body = readFrom(Assets as dyn FileSystem, "app/index.txt", 16)?
    print(body.toString().unwrap())
    print((Everything.readDir(".")?).size)
    Ok({})
}
''')
        (app / 'raw.bin').write_bytes(b'\0\xff')
        (app / 'large.bin').write_bytes(b'x' * 1200000)
        (app / 'label.txt').write_text('页面', encoding='utf-8')
        assets = app / 'frontend/dist'
        for name in ('app', 'empty', 'ignored'):
            (assets / name).mkdir(parents=True)
        page = assets / 'app/index.txt'
        page.write_text('first', encoding='ascii')
        (assets / 'app/bundle.map').write_bytes(b'map')
        secret = assets / 'ignored/secret.txt'
        secret.write_bytes(b'ignored')
        binary = executable(self.root / 'app-out')

        def build():
            self.cli('build', app, '-o', binary)
            return subprocess.check_output([binary], encoding='utf-8', timeout=10).splitlines()

        self.assertEqual(build(), ['first', '2'])
        before_executable = binary.stat().st_mtime_ns
        secret.write_bytes(b'a different excluded file')
        self.assertEqual(build(), ['first', '2'])
        self.assertEqual(binary.stat().st_mtime_ns, before_executable)
        before = page.stat()
        page.write_text('other', encoding='ascii')
        os.utime(page, ns=(before.st_atime_ns, before.st_mtime_ns))
        self.assertEqual(build(), ['other', '2'])
        (assets / 'another-empty').mkdir()
        self.assertEqual(build(), ['other', '3'])

    def test_published_package_reads_resources_from_the_archive(self):
        lib = self.package('lib', 'test/compiled-assets', '''import std.fs.{EmbeddedFileSystem}
pub const Files: EmbeddedFileSystem = #embed("frontend/dist")
''', kind='lib')
        assets = lib / 'frontend/dist'
        (assets / 'empty').mkdir(parents=True)
        (assets / 'logo.txt').write_bytes(b'lower')
        other = 'Logo.txt' if not (assets / 'Logo.txt').exists() else 'upper.txt'
        (assets / other).write_bytes(b'upper')
        registry = self.root / 'registry'
        self.cli('pack', lib, '--registry', registry)
        (assets / 'logo.txt').unlink()
        (assets / other).unlink()
        app = self.package('app', 'test/compiled-consumer', f'''import site.{{Files}}
import std.fs.{{FileSystem, readFrom}}
fn main(): Unit {{ verify().unwrap() }}
fn verify(): Result<Unit, Error> {{
    val fs = Files as dyn FileSystem
    print((readFrom(fs, "logo.txt", 16)?).toString().unwrap())
    print((readFrom(fs, "{other}", 16)?).toString().unwrap())
    print((Files.readDir("empty")?).size)
    Ok({{}})
}}
''', dependencies={'site': {'name': 'test/compiled-assets', 'version': '1.0.0', 'registry': str(registry)}})
        self.assertEqual(self.cli('run', app).stdout.splitlines(), ['lower', 'upper', '0'])

    def test_diagnostics_point_to_the_resource_declaration(self):
        app = self.package('app', 'test/embed-errors', '')
        source = app / 'src/main.ly'
        (app / 'raw.bin').write_bytes(b'\xff')
        for snippet, diagnostic in (
            ('const Invalid: String = #embed("raw.bin")', 'LYEM0003'),
            ('const Invalid: Bytes = #embed("../raw.bin")', 'LYEM0001'),
            ('const Invalid: Bytes = #embed("missing")', 'LYEM0002'),
            ('fn bad(): Unit { val data = #embed("raw.bin") }', 'LYEM0001'),
        ):
            with self.subTest(source=snippet):
                source.write_text(snippet, encoding='utf-8')
                errors = json.loads(self.cli('check', app, '--diagnostics=json', ok=False).stderr)
                self.assertTrue(any(item['code'] == diagnostic and 'main.ly' in str(item) for item in errors), errors)

    def test_directory_filter_skips_excluded_links(self):
        app = self.package('app', 'test/embed-links', '')
        (app / 'assets').mkdir()
        (app / 'file.txt').write_bytes(b'resource')
        try:
            (app / 'assets/link.txt').symlink_to(app / 'file.txt')
        except OSError as error:
            self.skipTest(str(error))
        source = app / 'src/main.ly'
        beginning = 'import std.fs.{EmbeddedFileSystem}\nfn main(): Unit {}\n'
        source.write_text(beginning + 'const Assets: EmbeddedFileSystem = #embed("assets", exclude: ["link.txt"])\n', encoding='utf-8')
        self.cli('check', app)
        source.write_text(beginning + 'const Assets: EmbeddedFileSystem = #embed("assets")\n', encoding='utf-8')
        self.assertIn('assets/link.txt', self.cli('check', app, ok=False).stderr)


if __name__ == '__main__':
    unittest.main()
