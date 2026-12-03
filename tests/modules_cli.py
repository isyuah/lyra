import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()


class Modules(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.app = self.root / 'app'
        self.lib = self.root / 'lib'
        self.env = {**os.environ, 'LYRA_CACHE': str(self.root / 'cache')}
        (self.app / 'src').mkdir(parents=True)
        (self.lib / 'src/net').mkdir(parents=True)
        (self.lib / 'lyra.json').write_text(json.dumps(dict(name='test/lib', version='0.1.0', kind='lib')))
        manifest = dict(name='test/app', version='0.1.0', dependencies={
            'cfg': dict(name='test/lib', version='^0.1.0', path='../lib')})
        (self.app / 'lyra.json').write_text(json.dumps(manifest))
        (self.lib / 'src/net/defaults.ly').write_text('fn hidden(): Int { 20 }\npub fn port(): Int { hidden() + 1 }\n')
        (self.lib / 'src/lib.ly').write_text('pub import self.net.{port as defaultPort}\n')
        self.source = self.app / 'src/main.ly'
        self.source.write_text('import cfg.{defaultPort as port}\nfn hidden(): Int { 1 }\nfn main(): Unit { print(port() * 2) }\n')

    def command(self, *args, ok=True):
        result = subprocess.run([COMPILER, *args], capture_output=True, text=True, timeout=25, env=self.env)
        self.assertEqual(result.returncode == 0, ok, result.stderr)
        return result

    def test_run_test_and_locked_rebuild(self):
        self.assertEqual(self.command('run', self.app).stdout, '42\n')
        shutil.rmtree(self.app / 'build')
        self.assertEqual(self.command('run', self.app, '--locked', '--offline', '--release').stdout, '42\n')
        self.command('check', self.lib)
        self.command('build', self.lib, ok=False)
        self.assertIn('LYC0003', self.command('test', self.lib, ok=False).stderr)
        (self.lib / 'tests').mkdir()
        (self.lib / 'tests/port.ly').write_text('import self.{defaultPort}\nfn main(): Unit { print(defaultPort()) }')
        self.assertIn('21\nok test/lib/port.ly', self.command('test', self.lib).stdout)

    def test_list_filter_and_report_test_results(self):
        cases = self.app / 'tests'
        cases.mkdir()
        (cases / 'bad.ly').write_text('fn main(): Unit { print(missing) }')
        (cases / 'runtime.ly').write_text('fn main(): Int { print("ran"); 7 }')
        (cases / 'syntax.ly').write_text('fn main(): Unit {\n    val x = ;\n}\n')
        (cases / 'working.ly').write_text('fn main(): Unit { print(42) }')
        (self.root / 'lyra.json').write_text('{"workspace":{"members":["app","lib"]}}')
        listed = json.loads(self.command('test', self.root, '--list', '--format=json').stdout)['tests']
        self.assertEqual([entry['id'] for entry in listed], [f'app/tests/{case}.ly' for case in ('bad', 'runtime', 'syntax', 'working')])
        self.assertTrue(all(entry['status'] == 'listed' for entry in listed))
        self.assertFalse((self.root / 'lyra.lock').exists())
        self.assertFalse((self.app / 'build').exists())

        run = self.command('test', self.root, '--format=json', '--timings', '--diagnostics=json', ok=False)
        bad, runtime, syntax, working = json.loads(run.stdout)['tests']
        self.assertEqual((bad['status'], bad['error']['code'], bad['error']['phase']), ('failed', 'LYN0001', 'build'))
        self.assertEqual((runtime['status'], runtime['exitCode'], runtime['stdout']), ('failed', 7, 'ran\n'))
        self.assertEqual((syntax['status'], syntax['error']['code'], syntax['error']['phase']), ('failed', 'LYP0001', 'build'))
        self.assertEqual((syntax['error']['line'], syntax['error']['column']), (2, 13))
        self.assertTrue(Path(syntax['error']['file']).samefile(cases / 'syntax.ly'), syntax['error'])
        self.assertEqual((syntax['timings']['checkMs'], syntax['timings']['runMs']), (0, 0))
        self.assertEqual({record['code'] for record in json.loads(run.stderr)}, {'LYN0001', 'LYP0001', 'LYC0003'})
        self.assertEqual((working['status'], working['stdout']), ('passed', '42\n'))
        self.assertEqual(self.command('test', self.app, '--list', '--filter', 'working').stdout, 'app/tests/working.ly\n')
        selected = json.loads(self.command('test', self.app, '--case', 'app/tests/working.ly', '--format=json').stdout)['tests']
        self.assertEqual([entry['id'] for entry in selected], ['app/tests/working.ly'])

        (self.app / 'tests/timeout.ly').write_text('fn main(): Unit { while true {} }', encoding='utf-8')
        timed = self.command('test', self.app, '--case', 'app/tests/timeout.ly', '--timeout-seconds', '1', '--format=json', ok=False)
        result, = json.loads(timed.stdout)['tests']
        self.assertEqual((result['status'], result['error']['code'], result['error']['phase']), ('failed', 'LYB0003', 'run'))
        self.assertNotIn('taskSnapshot', result)

    def test_timeout_reports_the_async_wait_chain_and_its_sources(self):
        cases = self.app / 'tests'
        cases.mkdir()
        source = cases / 'waiting.ly'
        source.write_text('''import std.net.{SocketAddress, listenTcp}

async fn channelWait(gate: Channel<Int>): Unit {
    val _ = await gate.receive()
}

async fn main(): Unit {
    val listener = (await listenTcp(SocketAddress.parse("127.0.0.1:0").unwrap())).unwrap()
    val _ = spawn listener.accept()
    val _ = spawn blocking { while true {} }
    val _ = spawn sleepMs(60000)
    await channelWait(Channel<Int>(0))
}
''', encoding='utf-8')
        arguments = ('test', self.app, '--case', 'tests/waiting.ly', '--timeout-seconds', '2', '--release')
        timed = self.command(*arguments, '--format=json', ok=False)
        result, = json.loads(timed.stdout)['tests']
        self.assertEqual((result['status'], result['error']['code']), ('failed', 'LYB0003'))
        self.assertIn('taskSnapshot', result, result)
        snapshot = result['taskSnapshot']
        self.assertEqual(snapshot['status'], 'captured')
        self.assertFalse(snapshot['truncated'])
        tasks = {task['id']: task for task in snapshot['tasks']}
        root, = [task for task in tasks.values() if 'owner' not in task]
        self.assertEqual((root['wait'], root['suspended']['line']), ('await', 12))
        self.assertTrue(Path(root['suspended']['file']).samefile(source), root['suspended'])
        channel_waiter = tasks[root['target']]
        self.assertEqual((channel_waiter['owner'], channel_waiter['wait'], channel_waiter['suspended']['line']), (root['id'], 'await', 4))
        channel = tasks[channel_waiter['target']]
        self.assertEqual((channel['owner'], channel['wait']), (channel_waiter['id'], 'channel-receive'))
        self.assertEqual({task.get('wait') for task in tasks.values()}, {'await', 'channel-receive', 'native-io', 'blocking', 'timer'})

        plain = self.command(*arguments, ok=False)
        self.assertIn('channel-receive', plain.stderr)
        self.assertIn('waiting.ly:12:', plain.stderr)

    def test_timings_and_shared_syntax_with_changes_between_entries(self):
        base = self.lib / 'src/net/defaults.ly'
        source = 'fn hidden(): Int { 20 }\npub fn port(): Int { hidden() + 1 }\n'
        base.write_bytes(source.encode('utf-8'))
        label = self.app / 'label.txt'
        label.write_text('before', encoding='utf-8')
        (self.app / 'src/reading.ly').write_text('''implicit (value: Reading): Int { value.number }
struct Reading(pub val number: Int)
''', encoding='utf-8')
        added = self.app / 'src/other.ly'
        added_source = '''implicit (value: Note): String { value.text }
struct Note(pub val text: String)
pub fn note(): String { Note("new") }
'''
        expressions = self.app / 'src/.expressions'
        expressions.mkdir()
        (expressions / 'increment.ly').write_text('''fn increment(target: String, argument: String): Syntax {
    quote { splice(syntaxArgument(0)) + 1 }
}
''', encoding='utf-8')
        (self.app / 'src/shared.ly').write_text('''import cfg.{defaultPort}
const Label: String = #embed("label.txt")

pub fn report(): String {
    val port: Int = Reading(#increment(defaultPort()))
    "${Label}:${port}"
}
''', encoding='utf-8')
        cases = self.app / 'tests'
        cases.mkdir()
        rewritten = json.dumps(source.replace('20', '30'))
        (cases / 'mutate.ly').write_text(f'''import self.{{report}}
import std.io.{{writeFile}}

fn main(): Unit {{
    print(report())
    writeFile({json.dumps(base.as_posix(), ensure_ascii=False)}, {rewritten}).unwrap()
    writeFile({json.dumps(label.as_posix(), ensure_ascii=False)}, "after").unwrap()
    writeFile({json.dumps(added.as_posix(), ensure_ascii=False)}, {json.dumps(added_source)}).unwrap()
}}
''', encoding='utf-8')
        (cases / 'read.ly').write_text('import self.{note, report}\nfn main(): Unit { print(report()); print(note()) }\n', encoding='utf-8')

        options = ('test', self.app, '--release', '--format=json', '--timings')
        mutate, read = json.loads(self.command(*options).stdout)['tests']
        self.assertEqual((mutate['stdout'], read['stdout']), ('before:22\n', 'after:32\nnew\n'))
        self.assertFalse(read['timings']['reusedBuild'])
        self.assertGreater(read['timings']['reusedFiles'], 0)

        cached, = json.loads(self.command(*options, '--case', 'tests/read.ly').stdout)['tests']
        self.assertEqual(cached['stdout'], 'after:32\nnew\n')
        self.assertTrue(cached['timings']['reusedBuild'])
        for phase in ('loadMs', 'parseMs', 'checkMs', 'codegenMs', 'linkMs', 'parsedFiles', 'reusedFiles'):
            self.assertEqual(cached['timings'][phase], 0)

    def test_benchmark_and_fuzz_suites_and_seeded_replay(self):
        (self.root / 'lyra.json').write_text('{"workspace":{"members":["app","lib"]}}')
        benchmarks = self.app / 'benchmarks'
        benchmarks.mkdir()
        (benchmarks / 'work.ly').write_text('''import std.testing.{benchmark, benchmarkAsync}

async fn main(): Unit {
    var count = 0
    val measured = benchmark(5, warmup: 2) { count += 1 }
    val asynchronous = await benchmarkAsync(2, async (): Unit => { await sleepMs(0); count += 1 }, warmup: 1)
    #assert(count == 10 && measured.iterations == 5 && asynchronous.iterations == 2)
    #assert(measured.perIteration().seconds >= 0 && asynchronous.elapsed.seconds >= 0)
    print(count)
}
''', encoding='utf-8')
        fuzz = self.app / 'fuzz'
        fuzz.mkdir()
        (fuzz / 'random.ly').write_text('''import std.testing.{fuzz}

fn main(): Unit {
    fuzz { random, index =>
        print("${index} ${random.nextUInt()}")
        #assert(index != 3, "generated case failed")
    }
}
''', encoding='utf-8')

        self.assertEqual(self.command('test', self.app, '--list').stdout, '')
        self.assertEqual(self.command('test', self.app, '--bench', '--list').stdout, 'app/benchmarks/work.ly\n')
        self.assertEqual(self.command('test', self.app, '--fuzz', '--list').stdout, 'app/fuzz/random.ly\n')
        benchmark, = json.loads(self.command('test', self.app, '--bench', '--format=json').stdout)['tests']
        self.assertEqual((benchmark['status'], benchmark['suite'], benchmark['stdout']), ('passed', 'benchmark', '10\n'))
        self.assertGreater(benchmark['runDurationNs'], 0)
        self.assertTrue((self.app / 'build/benchmarks/release').is_dir())

        options = ('test', self.app, '--fuzz', '--case', 'app/fuzz/random.ly', '--seed', '18446744073709551615', '--format=json')
        generated, = json.loads(self.command(*options, '--iterations', '5', ok=False).stdout)['tests']
        replay, = json.loads(self.command(*options, '--iteration', '3', ok=False).stdout)['tests']
        self.assertEqual((generated['status'], generated['suite'], generated['seed'], generated['iterations'], generated['firstIteration']),
                         ('failed', 'fuzz', '18446744073709551615', 5, 0))
        self.assertEqual((replay['status'], replay['iterations'], replay['firstIteration']), ('failed', 1, 3))
        self.assertEqual(len(generated['stdout'].splitlines()), 4)
        self.assertEqual(replay['stdout'].splitlines(), generated['stdout'].splitlines()[-1:])
        self.assertIn('fuzz replay: --fuzz --seed 18446744073709551615 --iteration 3', replay['stderr'])
        self.assertIn('generated case failed', replay['stderr'])
        self.assertEqual(self.command(*options, '--iterations', '0', '--diagnostics=json', ok=False).stdout, '')
        self.command('test', self.app, '--seed', '17', ok=False)

    def test_lcov_marks_unexecuted_lines_and_merges_test_processes(self):
        (self.app / 'src/coverage.ly').write_text('''pub fn branch(left: Bool): Int {
    if left {
        1
    } else {
        2
    }
}

pub fn unused(): Int {
    const value: Int =
        3
    return value
    4
}

pub fn optional(value: Int =
    7
): Int {
    value
}
''', encoding='utf-8')
        (self.app / 'src/workers.ly').write_text('''pub async fn workers(): Int {
    val action: () -> Int = () => {
        41
    }
    val number = await blocking {
        1
    }
    action() + number
}
''', encoding='utf-8')
        cases = self.app / 'tests'
        cases.mkdir()
        for name, condition, answer in [('left', 'true', 1), ('right', 'false', 2)]:
            (cases / f'{name}.ly').write_text('''import self.{branch, optional, workers}
import std.os.{args}

async fn main(): Unit {
    #assert(args().unwrap().size == 0)
    gcCollect()
    await sleepMs(0)
    #assert(branch(CONDITION) == ANSWER)
    #assert(await workers() == 42)
    OPTIONAL
}
'''.replace('CONDITION', condition).replace('ANSWER', str(answer)).replace(
                'OPTIONAL', '#assert(optional() == 7)' if condition == 'true' else ''), encoding='utf-8')

        report = self.root / '覆盖率.info'

        def lines(name='coverage.ly'):
            records = report.read_text(encoding='utf-8').split('end_of_record\n')
            source, = [record for record in records if f'/src/{name}\n' in record]
            self.assertNotIn('/tests/', ''.join(records))
            return dict(tuple(map(int, line[3:].split(','))) for line in source.splitlines() if line.startswith('DA:'))

        self.command('test', self.app, '--coverage', report, '--case', 'tests/right.ly')
        self.assertEqual(lines(), {2: 1, 3: 0, 5: 1, 10: 0, 12: 0, 17: 0, 19: 0})
        run = self.command('test', self.app, '--coverage', report, '--release', '--timings', '--format=json')
        left, right = json.loads(run.stdout)['tests']
        self.assertEqual((left['status'], right['status']), ('passed', 'passed'))
        self.assertGreater(right['timings']['reusedFiles'], 0)
        self.assertEqual(lines(), {2: 2, 3: 1, 5: 1, 10: 0, 12: 0, 17: 1, 19: 1})
        workers = lines('workers.ly')
        self.assertEqual({line: workers[line] for line in (3, 6)}, {3: 2, 6: 2})
        timed = self.command('test', self.app, '--case', 'tests/left.ly', '--coverage', report, '--timeout-seconds', '5', '--format=json')
        passed, = json.loads(timed.stdout)['tests']
        self.assertEqual(passed['status'], 'passed')
        self.assertNotIn('taskSnapshot', passed)
        self.command('test', self.app, '--case', 'tests/left.ly')
        self.assertTrue((self.app / 'build/test/debug').is_dir())
        self.assertTrue((self.app / 'build/test/coverage/debug').is_dir())

    def test_private_import_alias_and_cycles(self):
        cases = [('import cfg.net.{hidden}', 'LYN0003'), ('import cfg.net.{missing}', 'LYN0003'),
                 ('import other.net.{port}', 'LYN0003'), ('import cfg.net.{port as main}', 'LYN0002')]
        for declaration, code in cases:
            self.source.write_text(declaration + '\nfn main(): Unit {}')
            diagnostic, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
            self.assertEqual(diagnostic['code'], code)
            self.assertEqual(diagnostic['range']['start']['line'], 1)
        (self.lib / 'src/lib.ly').write_text('pub import self.net.{loop as defaultPort}')
        (self.lib / 'src/net/alias.ly').write_text('pub import self.{defaultPort as loop}')
        self.source.write_text('import cfg.{defaultPort}\nfn main(): Unit {}')
        diagnostic, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
        self.assertEqual(diagnostic['code'], 'LYN0004')

    def test_file_local_namespaces_and_shared_reexports(self):
        (self.app / 'src/net').mkdir()
        (self.app / 'src/net/defaults.ly').write_text('pub fn port(): Int { 7 }\n')
        (self.app / 'src/sibling.ly').write_text('''import self.net
import self.net.{port as siblingPort}
pub import cfg.net.{port as sharedPort}
fn localPort(): Int { net.port() + siblingPort() }
''')
        self.source.write_text('''import cfg.net
import self.net as localNet
import cfg.{
    defaultPort as port,
}
fn main(): Unit {
    print(net.port() + localNet.port() + localPort() + sharedPort() + port())
    val net = [3, 4]
    print(net.size)
}
''')
        self.assertEqual(self.command('run', self.app).stdout, '84\n2\n')

        for imports, body, code, detail in (
            ('import cfg.net\nimport self.net', '', 'LYN0002', 'net'),
            ('import cfg.net', 'port();', 'LYN0001', 'port'),
            ('', 'net.port();', 'LYN0001', 'net'),
            ('', 'siblingPort();', 'LYN0001', 'siblingPort'),
            ('import cfg.net', 'net.hidden();', 'LYN0003', 'net.hidden'),
            ('import cfg.net', 'val unused = net', 'LYN0003', 'net'),
            ('import cfg.net.port', '', 'LYN0003', '.{port}'),
            ('pub import cfg.net', '', 'LYP0001', '.{'),
            ('import cfg.net.{*}', '', 'LYP0001', None),
        ):
            with self.subTest(imports=imports, body=body):
                self.source.write_text(imports + '\nfn main(): Unit { ' + body + ' }')
                diagnostic, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
                self.assertEqual(diagnostic['code'], code, diagnostic)
                if detail:
                    self.assertIn(detail, diagnostic['message'])

    def test_qualified_generic_types_patterns_and_overloads(self):
        (self.lib / 'src/net/types.ly').write_text('''pub trait Readable { type Item; fn get(): Item }
pub struct Box<T>(pub val value: T) {
    pub type Item = T
    pub fn get(): T { value }
    pub static fn create(value: T): Box<T> { Box(value) }
}
pub enum State<T> { Missing, Ready(Box<T>) }
pub const Limit: Int = 42
pub fn identity<T>(value: T): T { value }
pub fn choose(value: Int): String { "int" }
pub fn choose(value: Bool): String { "bool" }
fn choose(value: String): String { "private" }
pub extension BoxOps<T> for Box<T> { fn unwrap(): T { this.value } }
''')
        self.source.write_text('''import cfg.net
import cfg.net.{BoxOps}
fn read<T: net.Readable<Item=Int>>(box: T): T.Item { box.get() }
fn use(box: dyn net.Readable<Item=Int>): Int { box.get() }
fn main(): Unit {
    val box: net.Box<Int> = net.Box<Int>.create(net.identity<Int>(net.Limit))
    val state: net.State<Int> = net.State<Int>.Ready(box)
    print(match state { net.State.Ready(net.Box(value: number)) => number, net.State.Missing => 0 })
    print(match box.get() { net.Limit => "limit", _ => "other" })
    print(read(box))
    print(use(box as dyn net.Readable<Item=Int>))
    print(box.unwrap())
    val choose: (Int) -> String = net.choose
    print(choose(7))
    print(net.choose(true))
}
''')
        self.assertEqual(self.command('run', self.app).stdout, '42\nlimit\n42\n42\n42\nint\nbool\n')

        for body, code in (
            ('net.choose("hidden");', 'LYT0019'),
            ('net.Box(7).unwrap();', 'LYN0001'),
        ):
            with self.subTest(body=body):
                self.source.write_text('import cfg.net\nfn main(): Unit { ' + body + ' }')
                diagnostic, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
                self.assertEqual(diagnostic['code'], code, diagnostic)
                self.assertNotIn('choose(String)', diagnostic['message'])

    def test_workspace_tests_use_member_not_sibling_entry(self):
        (self.root / 'lyra.json').write_text('{"workspace": {"members": ["app", "lib"]}}')
        self.command('check', self.root)
        self.assertEqual(self.command('run', self.app, '--locked').stdout, '42\n')
        self.command('run', self.root, ok=False)

    def test_struct_patterns_resolve_import_alias_and_check_field_visibility(self):
        (self.lib / 'src/net/box.ly').write_text('pub struct Box(pub val number: Int, val secret: Int)\n'
                                                 'pub fn makeBox(): Box { Box(42, 7) }\n')
        imports = 'import cfg.net.{Box as Item}\nimport cfg.net.{makeBox}\n'
        self.source.write_text(imports + 'fn main(): Unit { print(match makeBox() { Item(number: number) => number }) }\n')
        self.assertEqual(self.command('run', self.app).stdout, '42\n')
        self.source.write_text(imports + 'fn main(): Unit { match makeBox() { Item(secret: _) => {} } }\n')
        error, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
        self.assertEqual(error['code'], 'LYN0003')
        self.assertIn('secret', error['message'])

    def test_type_and_constant_aliases_through_reexports(self):
        (self.lib / 'src/net/types.ly').write_text('pub type Identity = Int\npub const Limit: Identity = 42\n', encoding='utf-8')
        (self.lib / 'src/lib.ly').write_text('pub import self.net.{Identity as Owner}\npub import self.net.{Limit as Capacity}\n', encoding='utf-8')
        self.source.write_text('''import cfg.{Owner as UserId}
import cfg.{Capacity as Limit}
type LocalId = UserId
fn classify(value: LocalId): String {
    match value { Limit => "full", `Limit` => "free ${Limit}" }
}
fn main(): Unit {
    val owner: UserId = 42
    print(classify(owner))
    print(classify(7))
}
''', encoding='utf-8')
        self.assertEqual(self.command('run', self.app).stdout, 'full\nfree 7\n')

    def test_generic_aliases_through_reexports_and_inference(self):
        (self.lib / 'src/net/types.ly').write_text('''
pub struct Entry<T>(pub val value: T)
pub type Page<T> = List<Entry<T>>
pub type Visit<T> = (T) -> String
pub fn first<T>(page: Page<T>): T { page[0].value }
pub fn visit<T>(item: T, format: Visit<T>): String { format(item) }
''')
        (self.lib / 'src/lib.ly').write_text('pub import self.net.{Page as Entries}\n')
        self.source.write_text('''
import cfg.{Entries as Page}
import cfg.net.{Entry}
import cfg.net.{first}
import cfg.net.{visit}
type Id<T> = T
fn forward<T>(items: Page<T>): T { first(items) }
fn main(): Unit {
    val page: Id<Id<Page<Int>>> = [Entry(42)]
    val boxed: Any = page
    print(boxed is List<Entry<Int>>)
    print(visit(forward(page)) { it.toString() })
}
''')
        self.assertEqual(self.command('run', self.app).stdout, 'true\n42\n')

    def test_enum_variants_and_implicit_conversion_across_modules(self):
        (self.lib / 'src/net/status.ly').write_text('''
enum Internal { Wait }
pub enum Status { Wait, Ready(Int) }
pub implicit (value: Status): Int { match value { Wait => 0, Ready(port) => port } }
''')
        self.source.write_text('''
import cfg.net.{Status as Endpoint}
fn identity<T>(value: T): T { value }
fn show(value: Int): Unit { print(value) }
fn main(): Unit {
    show(identity(Endpoint.Ready(42)))
    print(match identity(Endpoint.Wait) { Endpoint.Wait => 1, Ready(_) => 0 })
}
''')
        self.assertEqual(self.command('run', self.app, '--release').stdout, '42\n1\n')
        self.source.write_text('import cfg.net.{Internal}\nfn main(): Unit {}')
        error, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
        self.assertEqual(error['code'], 'LYN0003')

    def test_generic_record_import_keeps_one_nominal_type(self):
        (self.lib / 'src/net/status.ly').write_text('''
pub struct Status<Item>(pub val item: Item) {
    pub fn read(): Item { item }
    pub static fn make(value: Item): Status<Item> { Status(value) }
    pub static fn from<Input>(value: Input, transform: (Input) -> Item): Status<Item> {
        Status<Item>.make(transform(value))
    }
    static fn hidden(): Int { 7 }
}
pub fn wrap<Item>(value: Item): Status<Item> { Status(value) }
''')
        self.source.write_text('''
import cfg.net.{Status as Endpoint}
import cfg.net.{wrap}
fn show<Item>(value: Endpoint<Item>): Item { value.read() }
fn main(): Unit {
    print(show(wrap(42)))
    print(match Endpoint.make("network") { Endpoint(item: message) => message })
    print(Endpoint<Int>.from<String>("abc") { it.size }.read())
    val inferred: Endpoint<String> = Endpoint.from(7) { it.toString() }
    print(inferred.read())
}
''')
        self.assertEqual(self.command('run', self.app, '--release').stdout, '42\nnetwork\n3\n7\n')
        self.source.write_text('import cfg.net.{Status as Endpoint}\nfn main(): Unit { Endpoint<Int>.hidden(); }')
        diagnostic, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
        self.assertEqual(diagnostic['code'], 'LYN0003')

    def test_generic_enum_reexport_construct_and_match(self):
        (self.lib / 'src/net/load.ly').write_text('''
pub struct Entry<Item>(pub val value: Item)
pub enum Load<Item> { Pending, Ready(entry: Entry<Item>, next: Load<Item>), Failed(String) }
pub fn ready<Item>(item: Item): Load<Item> { Load.Ready(Entry(item), Load<Item>.Pending) }
''')
        (self.lib / 'src/lib.ly').write_text('pub import self.net.{Load as LoadState}\n')
        imports = '''import cfg.{LoadState as State}
import cfg.net.{Entry}
import cfg.net.{ready}
'''
        self.source.write_text(imports + '''fn head<Item>(state: State<Item>): Item? {
    match state { State.Pending => None, Ready(entry: Entry(value: value), next: _) => Some(value), Failed(_) => None }
}
fn main(): Unit {
    val pending: State<String> = State.Pending
    val inferred = State.Ready(Entry(41), State.Pending)
    val explicit = State<Int>.Ready(Entry(42), State<Int>.Pending)
    print(head(inferred) ?? 0)
    print(head(explicit) ?? 0)
    print(head(ready("ok")) ?? "missing")
    print(head(pending) ?? "pending")
}
''')
        for options in ((), ('--release',)):
            self.assertEqual(self.command('run', self.app, *options).stdout, '41\n42\nok\npending\n')
        for body, code, detail in (
            ('fn main(): Unit { val unresolved = State.Pending }', 'LYG0002', 'Item'),
            ('fn read(state: State<Int>): Int { match state { Pending => 0, Ready(_, _) => 1 } }\nfn main(): Unit {}', 'LYT0012', 'Failed'),
            ('fn main(): Unit { val invalid: State<Bool> = ready(42) }', 'LYT0001', 'Load<Int>'),
        ):
            self.source.write_text(imports + body)
            error, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
            self.assertEqual(error['code'], code)
            self.assertIn(detail, error['message'])

    def test_extension_group_visibility_priority_and_ambiguity(self):
        (self.lib / 'src/net/extensions.ly').write_text('''
pub class Box(val secret: Int) {
    pub fn choose(value: Int?): String { "member" }
    fn display(): String { "private" }
}
pub fn box(): Box { Box(42) }
pub extension BoxOps for Box {
    fn reveal(): Int { secret }
    fn choose(value: Int): String { "extension" }
    fn display(): String { "extension display" }
}
pub extension ListOps<T> for List<T> {
    fn transform<R>(body: (T) -> R): List<R> {
        val result: List<R> = []
        for item in this { result.add(body(item)) }
        result
    }
}
pub extension ExtraListOps<T> for List<T> {
    fn transform<R>(body: (T) -> R): List<R> { [] }
}
''')
        (self.lib / 'src/lib.ly').write_text('pub import self.net.{ListOps as ChainOps}\n')
        imports = '''import cfg.{ChainOps as Chain}
import cfg.net.{BoxOps}
import cfg.net.{box}
'''
        self.source.write_text(imports + '''fn main(): Unit {
    print(box().reveal())
    print(box().choose(1))
    print(box().display())
    val mapped = [1, 2].transform { it.toString() }.transform { it + "!" }
    print(mapped[1])
}
''')
        for options in ((), ('--release',)):
            self.assertEqual(self.command('run', self.app, *options).stdout, '42\nmember\nextension display\n2!\n')
        cases = (
            ('fn main(): Unit { [7].transform { it }; }', 'LYN0001', 'transform'),
            (imports + 'import cfg.net.{ExtraListOps}\nfn main(): Unit { [7].transform { it }; }', 'LYT0019', 'ExtraListOps'),
            ('import cfg.net.{Box}\nextension Bypass for Box { fn read(): Int { this.secret } }\nfn main(): Unit {}', 'LYN0003', 'secret'),
            ('extension Unbound<T> for Int { fn read(): Int { this } }\nfn main(): Unit {}', 'LYG0002', 'T'),
        )
        for body, code, detail in cases:
            self.source.write_text(body)
            error, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
            self.assertEqual(error['code'], code)
            self.assertIn(detail, error['message'])

    def test_public_signature_cannot_export_a_private_type_or_constraint(self):
        lib = self.lib / 'src/net/types.ly'
        self.source.write_text('import cfg.{make as aliased}\nfn main(): Unit {}')
        (self.lib / 'src/lib.ly').write_text('pub import self.net.{build as make}\n')
        declarations = '''struct Hidden(val value: Int)
trait Internal { fn read(): Int }
pub struct Box<Item>(pub val item: Item)
'''
        for leak, detail in (
            ('pub fn build<T>(value: T): List<(Hidden) -> Box<T>> { [] }', 'Hidden'),
            ('pub fn build(value: Box<Hidden>?): Unit {}', 'Hidden'),
            ('pub fn build<T: Internal>(value: T): Unit {}', 'Internal'),
            ('pub enum Leak<Item> { Value(Result<Item,Hidden>) }', 'Hidden'),
            ('pub class Leak<Item>(pub val field: Box<Hidden>)', 'Hidden'),
            ('pub trait Leak { fn hidden(): Hidden }', 'Hidden'),
            ('pub extension Leak for Hidden { fn read(): Int { value } }', 'Hidden'),
        ):
            with self.subTest(leak=leak):
                entry = '' if leak.startswith('pub fn build') else 'pub fn build(): Unit {}\n'
                lib.write_text(declarations + entry + leak)
                error, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
                self.assertEqual(error['code'], 'LYN0003')
                self.assertIn(detail, error['message'])
                self.assertIn('types.ly', error['file'])
        lib.write_text(declarations + '''pub class Counter(val state: Hidden) { pub fn read(): Int { state.value } }
pub fn build(): Counter { Counter(Hidden(42)) }
''')
        self.source.write_text('import cfg.{make as aliased}\nfn main(): Unit { print(aliased().read()) }')
        self.assertEqual(self.command('run', self.app).stdout, '42\n')

    def test_any_preserves_canonical_types_and_gc_roots(self):
        (self.lib / 'src/net/box.ly').write_text('''
pub class Box<Item>(pub var value: Item)
pub fn erase<T>(value: Box<T>): Any { value }
''')
        (self.lib / 'src/lib.ly').write_text('pub import self.net.{Box as Exported}\n')
        self.source.write_text('''
import cfg.{Exported as Original}
import cfg.net.{erase}
class Box<Item>(val value: Item)
async fn main(): Unit {
    val original = Original("same")
    val boxed = erase(original)
    val retained = erase(Original("only via Any"))
    await blocking { gcCollect() }
    print(boxed is Original<String>)
    print(boxed is Original<Int>)
    print(boxed is Box<String>)
    match boxed as? Original<String> {
        None => print("lost"),
        Some(value) => { value.value = "changed"; print(value == original) },
    }
    print(original.value)
    print((retained as? Original<String>)?.value ?? "lost")
}
''')
        for options in ((), ('--release',)):
            self.assertEqual(self.command('run', self.app, *options).stdout, 'true\nfalse\nfalse\ntrue\nchanged\nonly via Any\n')

    def test_dyn_dispatches_heterogeneous_methods_including_async(self):
        (self.lib / 'src/net/render.ly').write_text('''
pub trait Renderer { fn render(prefix: String): String; async fn later(): String }
pub trait Label { fn render(prefix: String): String }
pub struct Badge(pub val name: String) {
    pub fn render(prefix: Int): String { "unexpected overload" }
    pub fn render(prefix: String): String { prefix + name }
    pub async fn later(): String { print("activated"); name }
}
pub class Lamp<T>(pub var name: T) {
    pub fn render(prefix: String): String { prefix + "lamp" }
    pub async fn later(): String { "dynamic async" }
}
pub class Hidden() { fn render(prefix: String): String { prefix } }
pub fn pack<T: Renderer>(value: T): dyn Renderer { value as dyn Renderer }
''')
        (self.lib / 'src/lib.ly').write_text('pub import self.net.{Renderer as View}\n')
        imports = '''import cfg.{View}
import cfg.net.{Label}
import cfg.net.{Badge}
import cfg.net.{Lamp}
import cfg.net.{Hidden}
import cfg.net.{pack}
'''
        self.source.write_text(imports + '''
async fn main(): Unit {
    val all: List<dyn View> = [Badge("badge") as dyn View, pack(Lamp(42))]
    await blocking { gcCollect() }
    for item in all { print(item.render(prefix: "view ")) }
    val task = all[0].later()
    print("cold"); print(await task); print(await all[1].later())
    val simple = all[1] as dyn Label
    print(simple.render("simple "))
    val boxed: Any = all[0]
    match boxed as? dyn View {
        Some(view) => print(view.render("boxed ")),
        None => print("lost"),
    }
}
''')
        for options in ((), ('--release',)):
            self.assertEqual(self.command('run', self.app, *options).stdout,
                             'view badge\nview lamp\ncold\nactivated\nbadge\ndynamic async\nsimple lamp\nboxed badge\n')
        for body, code, detail in (
            ('val item: dyn View = Badge("badge")', 'LYT0001', 'dyn Renderer'),
            ('val items = [Badge("badge")]; val refs: List<dyn View> = items', 'LYT0001', 'List<dyn Renderer>'),
            ('val hidden = Hidden() as dyn Label', 'LYG0005', 'render'),
        ):
            self.source.write_text(imports + 'fn main(): Unit { ' + body + ' }')
            error, = json.loads(self.command('check', self.app, '--diagnostics=json', ok=False).stderr)
            self.assertEqual(error['code'], code)
            self.assertIn(detail, error['message'])


if __name__ == '__main__':
    unittest.main()
