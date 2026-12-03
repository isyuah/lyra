import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest

from platform_cli import WINDOWS, c_archive, executable


COMPILER = Path(sys.argv.pop(1)).resolve()
CMAKE = sys.argv.pop(1)

CALLBACK_C = '''#define _WIN32_WINNT 0x0A00
#define _XOPEN_SOURCE 700
#include <stdint.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
static SYNCHRONIZATION_BARRIER gate;
static HANDLE thread;
void ffiMeet(void) { EnterSynchronizationBarrier(&gate, SYNCHRONIZATION_BARRIER_FLAGS_NO_DELETE); }
#else
#include <pthread.h>
static pthread_barrier_t gate;
static pthread_t thread;
void ffiMeet(void) {
    int status = pthread_barrier_wait(&gate);
    if (status != 0 && status != PTHREAD_BARRIER_SERIAL_THREAD) abort();
}
#endif

typedef int64_t (*Callback)(void *, int16_t, double, uint8_t);
typedef void (*Notify)(void *);
static Callback saved;
static uintptr_t hiddenContext;
static int64_t threadResult;

int32_t ffiRead(const int32_t *values) { return values[0] + values[1]; }
void ffiSet(void *function, void *context) {
    saved = (Callback)function;
    hiddenContext = ~(uintptr_t)context;
}
int64_t ffiRun(int16_t amount, double scale, uint8_t enabled) {
    return saved((void *)~hiddenContext, amount, scale, enabled);
}
void ffiNotify(void *function, void *context) { ((Notify)function)(context); }

static void runCallbacks(void) {
    threadResult = ffiRun(7, 0.5, 1);
    if (ffiRun(0, 0.0, 0) != -9) abort();
}

#ifdef _WIN32
static DWORD WINAPI worker(void *unused) {
    (void)unused;
    runCallbacks();
    return 0;
}
void ffiStart(void) {
    if (!InitializeSynchronizationBarrier(&gate, 2, -1)) abort();
    thread = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    if (!thread) abort();
    ffiMeet();
}
int64_t ffiFinish(void) {
    ffiMeet();
    if (WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) abort();
    CloseHandle(thread);
    DeleteSynchronizationBarrier(&gate);
    return threadResult;
}
#else
static void *worker(void *unused) {
    (void)unused;
    runCallbacks();
    return NULL;
}
void ffiStart(void) {
    if (pthread_barrier_init(&gate, NULL, 2) || pthread_create(&thread, NULL, worker, NULL)) abort();
    ffiMeet();
}
int64_t ffiFinish(void) {
    ffiMeet();
    if (pthread_join(thread, NULL) || pthread_barrier_destroy(&gate)) abort();
    return threadResult;
}
#endif
'''


class Ffi(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='lyra-ffi-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.src = self.root / 'src'
        self.src.mkdir()
        self.main = self.src / 'main.ly'

    def command(self, *args, compiler=COMPILER, environment=None, success=True):
        result = subprocess.run([compiler, *args], cwd=self.root, env=environment, capture_output=True, text=True,
                                encoding='utf-8', timeout=45)
        self.assertEqual(result.returncode == 0, success, f'{args}\n{result.stdout}{result.stderr}')
        return result

    def archive(self, text, *flags):
        source = self.root / 'fixture.c'
        source.write_text(text, encoding='utf-8')
        return c_archive(source, self.root / 'ffiFixture', '-O2', '-Wall', '-Wextra', '-Werror', *flags)

    def build_and_run(self, source, archive, expected, debug_symbols=False):
        self.main.write_text(source, encoding='utf-8')
        modes = [[], ['--release']]
        if debug_symbols:
            modes.append(['--release', '--debug-info'])
        for mode in modes:
            with self.subTest(mode=mode):
                app = executable(self.root / 'app')
                self.command('build', self.root, *mode, '--link', archive, '-o', app)
                result = subprocess.run([app], capture_output=True, text=True, encoding='utf-8', timeout=25)
                self.assertEqual((result.returncode, result.stdout.splitlines(), result.stderr), (0, expected, ''))

    def test_aligned_native_pointer_loads_and_stores(self):
        archive = self.archive(CALLBACK_C)
        self.build_and_run('''extern fn ffiRead(pointer: CPtr): Int32;
fn markedOffset(): Int { print("offset"); 4 }
fn markedValue(): Int32 { print("value"); 21 }
fn main(): Unit {
    print(CPtr.nullPtr().isNull())
    print(try { unsafe { val invalid = CPtr.alloc(-1); false } } catch { true })
    val memory = unsafe { CPtr.alloc(bytes: 32) }
    defer unsafe { memory.free() }
    print(memory.isNull())
    unsafe {
        memory.writeInt32(0, 19)
        memory.writeInt32(value: markedValue(), offset: markedOffset())
        print(ffiRead(memory))
        memory.writeCPtr(8, memory.offset(4))
        print(memory.readCPtr(8).readInt32(0))
        memory.offset(16).writeFloat64(0, 1.5)
        print(memory.readFloat64(16))
        memory.writeUInt64(24, 18446744073709551615)
        print(memory.readUInt64(24))
    }
}''', archive, ['true', 'true', 'false', 'value', 'offset', '40', '21', '1.5', '18446744073709551615'])

    def test_callbacks_survive_gc_and_contain_exceptions_on_native_threads(self):
        archive = self.archive(CALLBACK_C)
        self.build_and_run('''extern fn ffiSet(function: CPtr, context: CPtr): Unit;
extern fn ffiRun(amount: Int16, scale: Float64, enabled: Bool): Int;
extern fn ffiNotify(function: CPtr, context: CPtr): Unit;
extern fn ffiStart(): Unit;
extern fn ffiMeet(): Unit;
extern fn ffiFinish(): Int;
class Captured(val name: String, val numbers: List<Int>)
exception CallbackProblem
fn make(numbers: List<Int>): CCallback {
    val captured = Captured("saved " + "capture", numbers)
    unsafe { CCallback.register((amount: Int16, scale: Float64, enabled: Bool): Int => {
        if !enabled { throw CallbackProblem(captured.name + ":" + amount.toString()) }
        if amount == 7 {
            ffiMeet()
            for index in 0..<256 { captured.numbers.add(index) }
            ffiMeet()
        }
        gcCollect()
        print(captured.name)
        captured.numbers[0] + amount + (if scale == 0.5 { 5 } else { 0 })
    }, fallback: -9) }
}
fn installWithoutLocalRoot(): Unit {
    val handle = make([30, 11])
    unsafe { ffiSet(handle.function(), handle.context()) }
}
fn main(): Unit {
    installWithoutLocalRoot()
    gcCollect()
    print(ffiRun(1, 0.0, true))
    val numbers = [30, 11]
    val callback = make(numbers)
    unsafe { ffiSet(callback.function(), callback.context()) }
    ffiStart()
    for index in 0..<256 { numbers.add(-index) }
    gcCollect()
    print(ffiFinish())
    print(numbers.size)
    gcCollect()
    print(ffiRun(1, 0.0, false))
    print(match callback.takeError() { Some(error) => error.message, None => "missing" })
    print(callback.takeError() == None)
    val notify = unsafe { CCallback.register((): Unit => { throw Exception("notification") }) }
    unsafe { ffiNotify(notify.function(), notify.context()); notify.close() }
    print(match notify.takeError() { Some(error) => error.message, None => "missing" })
    unsafe {
        ffiSet(CPtr.nullPtr(), CPtr.nullPtr())
        callback.close(); callback.close()
        print(callback.function().isNull()); print(callback.context().isNull())
    }
}''',
            archive, ['saved capture', '31', 'saved capture', '42', '514', '-9', 'saved capture:0', 'true', 'notification', 'true', 'true'],
            debug_symbols=True)

    def test_borrowed_native_buffers_stay_live_during_reentrant_collection(self):
        archive = self.archive('''#include <lyra/string.h>
#include <stdint.h>
#include <string.h>

int64_t ffiBorrow(const LyraString *text, const LyraBytes *bytes, void *function, void *context) {
    LyraStringView label = lyraStringView(text);
    LyraBytesView data = lyraBytesView(bytes);
    ((void (*)(void *))function)(context);
    return label.size == 7 && memcmp(label.data, "label 7", 7) == 0 &&
           data.size == 2 && data.data[0] == 0 && data.data[1] == 255;
}
''', '-I', str(Path(__file__).resolve().parent.parent / 'include'))
        self.build_and_run('''extern fn ffiBorrow(text: String, bytes: Bytes, function: CPtr, context: CPtr): Int;
fn main(): Unit {
    unsafe {
        val notify = CCallback.register((): Unit => {
            gcCollect()
            val replacements: List<String> = []
            for index in 0..<128 { replacements.add("other " + index.toString()) }
            gcCollect()
        })
        defer notify.close()
        print(ffiBorrow("label " + 7.toString(), Bytes.fromHex("00ff").unwrap(), notify.function(), notify.context()))
    }
}''', archive, ['1'], debug_symbols=True)

    def test_unsafe_boundary_and_callback_signature_errors(self):
        cases = [
            ('CPtr.alloc(4)', 'alloc'),
            ('CPtr.nullPtr().readInt32(0)', 'readInt32'),
            ('CPtr.nullPtr().free()', 'free'),
            ('CCallback.register((): Unit => {})', 'register'),
            ('unsafe { CCallback.register((): Int => { 1 }) }', 'register'),
            ('unsafe { CCallback.register((text: String): Unit => { print(text) }) }', '(text:'),
            ('unsafe { CCallback.register(async (): Int => { 1 }, fallback: 0) }', 'async'),
        ]
        for expression, marker in cases:
            with self.subTest(expression=expression):
                source = 'fn main(): Unit { val probe = ' + expression + ' }'
                self.main.write_text(source, encoding='utf-8')
                result = self.command('check', self.root, '--diagnostics=json', success=False)
                diagnostic, = json.loads(result.stderr)
                self.assertEqual(diagnostic['code'], 'LYF0002', result.stderr)
                self.assertEqual(diagnostic['range']['start']['offset'], source.index(marker))

    def test_sdk_managed_handle_is_not_a_public_ffi_type(self):
        self.main.write_text('extern fn hostHandle(): ManagedHandle;\nfn main(): Unit {}', encoding='utf-8')
        result = self.command('check', self.root, '--diagnostics=json', success=False)
        diagnostic, = json.loads(result.stderr)
        self.assertEqual(diagnostic['code'], 'LYT0003', result.stderr)

    def test_relocated_sdk_imports_and_links_header_without_host_tools(self):
        sdk = self.root / 'SDK 搬迁'
        staged = self.root / 'staged'
        installed = subprocess.run([CMAKE, '--install', COMPILER.parent.parent, '--prefix', staged], capture_output=True, text=True, encoding='utf-8', timeout=120)
        self.assertEqual(installed.returncode, 0, installed.stderr)
        shutil.move(staged, sdk)
        compiler = executable(sdk / 'bin/lyra')
        headers = self.root / '头 文件'
        headers.mkdir()
        (headers / 'shared.h').write_text('#include <stdint.h>\ntypedef int16_t Small;\nint hidden(void);\n')
        header = self.root / '接口 API.h'
        header.write_text('''#include <shared.h>
#include <stddef.h>
#if EXPOSE_API
long platformWidth(long val);
Small match(Small value);
_Bool invert(_Bool value);
size_t measure(const int32_t *values, size_t count);
Small match(Small renamed);
#endif
''', encoding='utf-8')
        archive = self.archive('''#include <stdint.h>
#include <stddef.h>
long platformWidth(long val) { return val + sizeof(long); }
int16_t match(int16_t value) { return value - 1; }
_Bool invert(_Bool value) { return !value; }
size_t measure(const int32_t *values, size_t count) { return values ? count : 0; }
''')
        environment = {'PATH': ''}
        if WINDOWS:
            environment['SystemRoot'] = os.environ['SystemRoot']
        binding = self.src / 'binding.ly'
        result = self.command('import-c', header, '-I', headers, '-DEXPOSE_API=1', '-o', binding, '--diagnostics=json',
                              compiler=compiler, environment=environment)
        self.assertEqual(json.loads(result.stderr), [])
        self.assertEqual(result.stdout, '')
        code = binding.read_text(encoding='utf-8')
        native_long = 'Int32' if WINDOWS else 'Int64'
        self.assertIn(f'`platformWidth`(`val`: {native_long}): {native_long}', code)
        self.assertEqual(code.count('`match`('), 1)
        self.assertNotIn('hidden', code)
        self.command('import-c', header, '-I', headers, '-DEXPOSE_API=1', '-o', binding, compiler=compiler,
                     environment=environment, success=False)
        self.assertEqual(binding.read_text(encoding='utf-8'), code)
        self.main.write_text('''fn main(): Unit {
    print(platformWidth(1))
    print(`match`(-2))
    print(invert(false)); print(invert(true))
    unsafe {
        val memory = CPtr.alloc(4)
        defer memory.free()
        print(measure(memory, 7))
    }
}''', encoding='utf-8')
        ran = self.command('run', self.root, '--release', '--link', archive, compiler=compiler)
        self.assertEqual(ran.stdout.splitlines(), ['5' if WINDOWS else '9', '-3', 'true', 'false', '7'])

        registry = self.root / 'registry'
        def package(directory, name, code, **manifest):
            root = self.root / directory
            (root / 'src').mkdir(parents=True)
            (root / 'src/main.ly').write_text(code, encoding='utf-8')
            (root / 'lyra.json').write_text(json.dumps(dict(name=name, version='1.0.0', **manifest)), encoding='utf-8')
            return root

        leaf = package('原生层', 'native/leaf', 'pub fn marker(): Int { 1 }', kind='lib', native={
            'sources': ['native/count.c', 'native/bridge.cpp', 'native/text.cc', 'native/size.cxx'],
            'headers': ['native/include/count.h', 'native/include/text.hpp'],
            'includeDirs': ['native/include'],
        })
        (leaf / 'native/include').mkdir(parents=True)
        (leaf / 'native/include/count.h').write_text('''#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C"
#endif
int32_t adjustedCount(int32_t amount);
''', encoding='utf-8')
        (leaf / 'native/include/text.hpp').write_text('''#pragma once
#include <count.h>
#include <span>
#include <string>

std::string makeText(int32_t amount);
int32_t textSize(std::span<const char> text);
''', encoding='utf-8')
        (leaf / 'native/count.c').write_text('''#include <count.h>
#include <stdlib.h>
#ifdef __cplusplus
#error The C source must be compiled as C.
#endif
int32_t adjustedCount(int32_t amount) { return abs(amount) + 5; }
''', encoding='utf-8')
        (leaf / 'native/text.cc').write_text('''#include <text.hpp>
std::string makeText(int32_t amount) { return std::string(adjustedCount(amount), 'L'); }
''', encoding='utf-8')
        (leaf / 'native/size.cxx').write_text('''#include <text.hpp>

struct TextBytes {
    std::span<const char> bytes;
    auto size(this const TextBytes& self) { return self.bytes.size(); }
};

int32_t textSize(std::span<const char> text) { return static_cast<int32_t>(TextBytes{text}.size()); }
''', encoding='utf-8')
        (leaf / 'native/bridge.cpp').write_text('''#include <text.hpp>
#include <stdexcept>

extern "C" int32_t nativeCount(int32_t amount) noexcept {
    try {
        if (amount == 0) throw std::invalid_argument("empty input");
        const auto text = makeText(amount);
        return textSize(std::span<const char>(text.data(), text.size()));
    } catch (const std::exception&) {
        return -1;
    }
}
''', encoding='utf-8')
        first, second = self.root / 'first.lypkg', self.root / 'second.lypkg'
        self.command('pack', leaf, '-o', first, compiler=compiler, environment=environment)
        (leaf / 'native/unused.cpp').write_text('#error unused native input\n')
        self.command('pack', leaf, '-o', second, compiler=compiler, environment=environment)
        self.assertEqual(first.read_bytes(), second.read_bytes())
        self.command('pack', leaf, '--registry', registry, compiler=compiler, environment=environment)
        bridge = package('bridge', 'native/bridge', 'extern fn nativeCount(value: Int32): Int32;\n'
                         'pub fn count(value: Int32): Int32 { nativeCount(value) }', kind='lib', dependencies={
                             'leaf': {'name': 'native/leaf', 'version': '1.0.0', 'registry': 'self'},
                         })
        self.command('pack', bridge, '--registry', registry, compiler=compiler, environment=environment)
        app = package('测试 应用', 'native/app', 'import bridge.{count}\nfn main(): Unit { print(count(-39)); print(count(0)) }', dependencies={
            'bridge': {'name': 'native/bridge', 'version': '1.0.0', 'registry': str(registry)},
        })
        cached_environment = {**environment, 'LYRA_CACHE': str(self.root / 'cache')}
        for options in ((), ('--release',)):
            with self.subTest(options=options):
                ran = self.command('run', app, '--offline', *options, compiler=compiler, environment=cached_environment)
                self.assertEqual(ran.stdout.splitlines(), ['44', '-1'])

    def test_native_cache_tracks_transitive_headers_and_include_search(self):
        native = self.root / 'native'
        native.mkdir()
        early, late = self.root / 'first headers', self.root / 'last headers'
        early.mkdir()
        late.mkdir()
        value = native / 'value.h'
        value.write_text('#define BASE 20\n')
        (native / 'api.h').write_text('#include "value.h"\n')
        (late / 'choice.h').write_text('#define CHOICE 1\n')
        (native / 'primary.c').write_text('''#include "api.h"
#include <choice.h>
int primary(void) { return BASE + CHOICE; }
''')
        (native / 'other.c').write_text('int other(void) { return 2; }\n')
        (self.root / 'lyra.json').write_text(json.dumps(dict(name='test/native-cache', version='1.0.0', native={
            'sources': ['native/primary.c', 'native/other.c'], 'headers': ['native/api.h', 'native/value.h'],
        })))

        def lyra(offset):
            self.main.write_text(f'''extern fn primary(): Int32;
extern fn other(): Int32;
fn main(): Unit {{ print(primary() + other() + {offset}) }}
''')

        cache = self.root / 'cache'
        output = executable(self.root / 'app')
        environment = {**os.environ, 'CPATH': os.pathsep.join(map(str, (early, late))), 'LYRA_CACHE': str(cache)}
        native_cache = cache / 'compiler/native'
        stamp = 1_000_000_000

        def build_and_read(expected, *flags):
            self.command('build', self.root, '--release', '-o', output, *flags, environment=environment)
            ran = subprocess.run([output], capture_output=True, timeout=10)
            self.assertEqual((ran.returncode, ran.stdout), (0, f'{expected}\n'.encode()))

        lyra(0)
        build_and_read(23)
        objects = set((native_cache / 'objects').glob('*.object'))
        self.assertEqual(len(objects), 2)
        archive, = (native_cache / 'archives').glob('*.archive')
        os.utime(output, ns=(stamp, stamp))
        build_and_read(23)
        self.assertEqual(output.stat().st_mtime_ns, stamp)

        for cached in objects | {archive}:
            os.utime(cached, ns=(stamp, stamp))
        lyra(10)
        build_and_read(33)
        for cached in objects | {archive}:
            self.assertEqual(cached.stat().st_mtime_ns, stamp)

        broken_object = next(iter(objects))
        for cached in (broken_object, archive):
            cached.write_bytes(b'corrupt')
        build_and_read(33)
        for cached in (broken_object, archive):
            self.assertNotEqual(cached.read_bytes(), b'corrupt')

        original = value.stat()
        value.write_text('#define BASE 30\n')
        os.utime(value, ns=(original.st_atime_ns, original.st_mtime_ns))
        build_and_read(43)
        self.assertEqual(len(set((native_cache / 'objects').glob('*.object')) - objects), 1)
        (early / 'choice.h').write_text('#define CHOICE 5\n')
        build_and_read(47)
        os.utime(output, ns=(stamp, stamp))
        build_and_read(47, '--rebuild')
        self.assertNotEqual(output.stat().st_mtime_ns, stamp)

    def test_native_cache_cannot_restore_assembly_with_external_data(self):
        native = self.root / 'native'
        native.mkdir()
        (native / 'fixture.c').write_text(r'''__asm__(".data\n.globl payload\npayload:\n.incbin \"payload.bin\"\n.text");
extern const unsigned char payload[];
int payloadByte(void) { return payload[0]; }
''')
        (self.root / 'lyra.json').write_text(json.dumps(dict(name='test/native-assembly', version='1.0.0', native={
            'sources': ['native/fixture.c'],
        })))
        self.main.write_text('extern fn payloadByte(): Int32;\nfn main(): Unit { print(payloadByte()) }')

        payload = self.root / 'payload.bin'
        for byte in (13, 29):
            payload.write_bytes(bytes([byte]))
            ran = self.command('run', self.root, '--release')
            self.assertEqual(ran.stdout, f'{byte}\n')

    def test_release_discards_unused_native_sections_and_keeps_function_addresses(self):
        native = self.root / 'native'
        native.mkdir()
        marker = b'lyra-unused-native-data-51d97d'
        (native / 'fixture.c').write_text(f'''char unused_native_data[] = "{marker.decode()}";
int identicalOne(void) {{ return 5; }}
int identicalTwo(void) {{ return 5; }}
static int (*volatile first)(void) = identicalOne;
static int (*volatile second)(void) = identicalTwo;
static int initialized;
__attribute__((constructor)) static void initialize(void) {{ initialized = 7; }}
#ifndef _WIN32
__attribute__((used, section("lyra_probes"))) static int registration = 3;
extern int __start_lyra_probes[];
#endif
int sectionsProbe(void) {{
    if (first == second) return -1;
#ifndef _WIN32
    return initialized + first() + second() + *__start_lyra_probes;
#else
    return initialized + first() + second();
#endif
}}
''')
        (self.root / 'lyra.json').write_text(json.dumps(dict(name='test/native-sections', version='1.0.0', native={
            'sources': ['native/fixture.c'],
        })))
        self.main.write_text('extern fn sectionsProbe(): Int32;\nfn main(): Unit { print(sectionsProbe()) }')
        output = executable(self.root / 'app')
        self.command('build', self.root, '-o', output)
        self.assertIn(marker, output.read_bytes())
        expected = b'17\n' if WINDOWS else b'20\n'
        for flags in ((), ('--debug-info',)):
            with self.subTest(flags=flags):
                self.command('build', self.root, '--release', '-o', output, *flags)
                self.assertNotIn(marker, output.read_bytes())
                ran = subprocess.run([output], capture_output=True, timeout=10)
                self.assertEqual((ran.returncode, ran.stdout), (0, expected))

    def test_native_archive_requires_a_valid_archive_for_this_target(self):
        current = 'windows-x64' if WINDOWS else ('linux-arm64' if platform.machine() == 'aarch64' else 'linux-x64')
        other = 'linux-x64' if WINDOWS else 'windows-x64'
        native = self.root / 'native'
        native.mkdir()
        archive = self.archive('int fixture(void) { return 31; }')
        shutil.copyfile(archive, native / 'fixture.a')
        (native / 'invalid.a').write_bytes(b'not an archive')
        self.main.write_text('extern fn fixture(): Int32;\nfn main(): Unit { print(fixture()) }', encoding='utf-8')
        manifest = self.root / 'lyra.json'

        def configure(archives):
            manifest.write_text(json.dumps(dict(name='test/fixture', version='1.0.0', native={'archives': archives})))

        configure({other: ['native/invalid.a'], current: ['native/fixture.a']})
        self.assertEqual(self.command('run', self.root).stdout.splitlines(), ['31'])
        configure({other: ['native/fixture.a']})
        missing = self.command('build', self.root, '--diagnostics=json', success=False)
        self.assertEqual(json.loads(missing.stderr)[0]['code'], 'LYB0004')
        configure({current: ['native/invalid.a']})
        invalid = self.command('build', self.root, '--diagnostics=json', success=False)
        self.assertEqual(json.loads(invalid.stderr)[0]['code'], 'LYB0004')

    def test_import_keeps_supported_bindings_and_diagnoses_unmapped_declarations(self):
        header = self.root / 'case.h'
        header.write_text('''struct Data { int value; };
extern int counter;
struct Data byValue(void);
int variableArgs(int amount, ...);
static inline int inlineHelper(void) { return 0; }
int supported(struct Data *opaque);
''', encoding='utf-8')
        imported = self.command('import-c', header, '--diagnostics=json')
        self.assertEqual(imported.stdout.splitlines(), ['pub extern fn `supported`(`opaque`: CPtr): Int32;'])
        diagnostics = json.loads(imported.stderr)
        self.assertEqual([(issue['code'], issue['severity'], issue['range']['start']['line']) for issue in diagnostics],
                         [('LYF0004', 'warning', line) for line in (2, 3, 4, 5)])
        self.assertTrue(all(Path(issue['file']) == header for issue in diagnostics))

        header.write_text('#include "definitelyAbsent.h"\nint supported(void);\n', encoding='utf-8')
        imported = self.command('import-c', header, '--diagnostics=json', success=False)
        diagnostic, = json.loads(imported.stderr)
        self.assertEqual(imported.stdout, '')
        self.assertEqual((diagnostic['code'], diagnostic['range']['start']['line']), ('LYF0003', 1))

    def test_import_adapter_uses_c_abi_for_records_inline_globals_and_variadic_promotions(self):
        native = self.root / 'native'
        native.mkdir()
        header = native / 'header.h'
        header.write_text('''#include <stdint.h>
typedef struct { int32_t x; double y; } Point;
struct Mix { Point *pointer; int16_t offset; };
extern int32_t counter;
extern const int32_t base;
Point addPoint(Point first, Point second);
static inline int32_t builtIn(int32_t value) { return value + EXTRA; }
double sum(int32_t count, ...);
''', encoding='utf-8')
        (native / 'fixture.c').write_text('''#define EXTRA 7
#include "header.h"
#include <stdarg.h>
int32_t counter = 5;
const int32_t base = 11;
Point addPoint(Point first, Point second) { return (Point){ first.x + second.x, first.y + second.y }; }
double sum(int32_t count, ...) {
    va_list args;
    va_start(args, count);
    int integer = va_arg(args, int);
    double real = va_arg(args, double);
    va_end(args);
    return count + integer + real;
}
''', encoding='utf-8')
        bindings, adapter = self.src / 'binding.ly', native / 'bridge.c'
        inputs = ('import-c', header, '-DEXTRA=7', '--adapter', adapter, '--diagnostics=json')
        request = self.command(*inputs, '-o', bindings, '--varargs', 'sum=sumValues(Int16,Float32)')
        self.assertEqual(json.loads(request.stderr), [])
        self.command(*inputs, '-o', self.src / 'second.ly', success=False)
        self.assertFalse((self.src / 'second.ly').exists())
        (self.root / 'lyra.json').write_text(json.dumps(dict(name='test/bridge', version='1.0.0', native={
            'sources': ['native/bridge.c', 'native/fixture.c'], 'headers': ['native/header.h'],
        })))
        self.main.write_text('''fn main(): Unit {
    val point = addPoint(CRecordPoint(12, 1.5), CRecordPoint(-2, 0.75))
    print(point.x); print(point.y)
    print(counter()); counter(9); print(counter()); print(base())
    print(builtIn(35)); print(sumValues(2, -3, 2.5))
}''', encoding='utf-8')
        environment = {'PATH': ''}
        if WINDOWS:
            environment['SystemRoot'] = os.environ['SystemRoot']
        for mode in ([], ['--release']):
            result = self.command('run', self.root, *mode, environment=environment)
            self.assertEqual(result.stdout.splitlines(), ['10', '2.25', '5', '9', '11', '42', '1.5'])

    def test_import_adapter_copies_nested_structs_and_fixed_arrays_by_value(self):
        native = self.root / 'native'
        native.mkdir()
        header = native / 'header.h'
        header.write_text('''#include <stdint.h>
typedef struct Point { int32_t x; double y; } Point;
typedef uint16_t Grid[2][3];
#pragma pack(push, 1)
typedef struct Packet {
    uint8_t tag;
    Point point;
    Grid grid;
    Point route[2];
    struct { int16_t count; _Bool valid; } details;
} Packet;
#pragma pack(pop)
Packet transform(Packet value);
int calls(void);
typedef struct Aligned { _Alignas(32) int32_t marker; const uint16_t preserved[2]; } Aligned;
Aligned bump(Aligned value);
struct Flexible { int size; int values[]; };
void skipFlexible(struct Flexible value);
struct Bits { unsigned value : 1; };
void skipBits(struct Bits value);
''', encoding='utf-8')
        (native / 'fixture.c').write_text('''#include "header.h"
static int count;
int calls(void) { return count; }
Aligned bump(Aligned value) { return (Aligned){ value.marker + 7, { value.preserved[1], value.preserved[0] } }; }
Packet transform(Packet value) {
    ++count;
    value.tag += 1;
    value.point.y += value.point.x;
    value.grid[1][2] += value.grid[0][1];
    value.route[0] = value.route[1];
    value.details.count += 4;
    value.details.valid = !value.details.valid;
    return value;
}
''', encoding='utf-8')
        bindings, adapter = self.src / 'bindings.ly', native / 'bridge.c'
        imported = self.command('import-c', header, '-o', bindings, '--adapter', adapter, '--diagnostics=json')
        warnings = json.loads(imported.stderr)
        self.assertEqual([warning['code'] for warning in warnings], ['LYF0004', 'LYF0004'])
        self.assertIn('skipFlexible', warnings[0]['message'])
        self.assertIn('skipBits', warnings[1]['message'])
        (self.root / 'lyra.json').write_text(json.dumps(dict(name='test/aggregate', version='1.0.0', native={
            'sources': ['native/bridge.c', 'native/fixture.c'], 'headers': ['native/header.h'],
        })))
        self.main.write_text('''fn main(): Unit {
    val row1: FrozenList<UInt16> = FrozenList([1, 2, 3])
    val row2: FrozenList<UInt16> = FrozenList([4, 5, 6])
    val short: FrozenList<UInt16> = FrozenList([8])
    val route = FrozenList([CRecordPoint(7, 1.25), CRecordPoint(9, 2.5)])
    val details = CRecordPacket_details(12, true)
    val point = CRecordPoint(3, 0.5)
    try {
        val _ = transform(CRecordPacket(1, point, FrozenList([row1, short]), route, details))
        #assert(false, "short C array passed validation")
    } catch e: BoundsError { print(e.message) }
    #assert(calls() == 0)
    val original = CRecordPacket(1, point, FrozenList([row1, row2]), route, details)
    val result = transform(original)
    #assert(calls() == 1)
    #assert(result.tag == 2 && result.point.x == 3 && result.point.y == 3.5)
    #assert(result.grid.size == 2 && result.grid[1].size == 3 && result.grid[1][2] == 8)
    #assert(result.route[0].x == 9 && result.route[0].y == 2.5)
    #assert(result.details.count == 16 && !result.details.valid)
    #assert(original.grid[1][2] == 6 && original.route[0].x == 7 && original.details.valid)
    val preserved: FrozenList<UInt16> = FrozenList([15, 25])
    val aligned = bump(CRecordAligned(5, preserved))
    #assert(aligned.marker == 12 && aligned.preserved[0] == 25 && aligned.preserved[1] == 15)
    print("round trip")
}
''', encoding='utf-8')
        for mode in ([], ['--release']):
            with self.subTest(mode=mode):
                result = self.command('run', self.root, *mode)
                self.assertEqual(result.stdout.splitlines(), ['CRecordPacket.grid requires 3 elements at dimension 2', 'round trip'])
        header.write_text(header.read_text(encoding='utf-8').replace('Grid[2][3]', 'Grid[2][4]'), encoding='utf-8')
        stale = self.command('build', self.root, '--release', success=False)
        self.assertIn('C array length differs; regenerate the bindings', stale.stderr)


if __name__ == '__main__':
    unittest.main()
