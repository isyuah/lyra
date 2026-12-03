import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()


def target_entries(report, target='windows-x64'):
    return [{**entry, **variant} for entry in report['entries'] for variant in entry['variants'] if target in variant['targets']]


class Reference(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name) / '中文 项目'
        self.root.mkdir()

    def write(self, path, source, eol='\n'):
        target = self.root / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(source.replace('\n', eol).encode('utf-8'))
        return target

    def command(self, *args, ok=True):
        result = subprocess.run([COMPILER, 'doc', *args], cwd=self.root, capture_output=True, timeout=75,
                                env={**os.environ, 'LYRA_CACHE': str(self.root / 'cache')})
        if ok:
            self.assertEqual(result.returncode, 0, result.stderr.decode('utf-8', errors='replace'))
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
        return result

    def test_attached_members_and_public_derivation_are_documented_with_the_type(self):
        self.write('lyra.json', '{"name":"test/models","version":"0.1.0","kind":"lib"}')
        self.write('src/model.ly', '#derive(Json, public)\npub struct Item(pub val id: Int)\n'
                   'pub trait Identity { static fn create(id: Int): Self }\n')
        self.write('src/factory.ly', 'attached Item satisfies Identity {\n'
                   '    /// Builds an item.\n    pub static fn create(id: Int): Item { Item(id) }\n}\n')
        reference = json.loads(self.command(self.root).stdout)
        entries = {entry['qualifiedName']: entry for entry in target_entries(reference)}
        item = entries['test/models::Item']
        self.assertEqual(item['publicExpansions'], {'derive': ['fromJson', 'fromJsonIgnoringUnknownFields', 'jsonCodec', 'toJson']})
        method = entries['test/models::Item.create']
        self.assertEqual((method['kind'], method['ownerId'], method['source']['file']), ('staticMethod', item['id'], 'src/factory.ly'))
        generated = entries['test/models::Item.jsonCodec']
        self.assertEqual((generated['generated'], generated['ownerId'], generated['source']['line']), (True, item['id'], 1))
        self.assertEqual(entries['test/models::Identity.create']['signature'], 'static fn create(id: Int): Self')

    def test_package_exports_reexports_members_and_generated_api(self):
        self.write('lyra.json', '{"workspace": {"members": ["data", "facade"]}}')
        self.write('data/lyra.json', '{"name":"test/data","version":"0.1.0","kind":"lib"}')
        self.write('facade/lyra.json', '{"name":"test/facade","version":"0.1.0","kind":"lib",'
                   '"dependencies":{"data":{"name":"test/data","version":"0.1.0","path":"../data"}}}')
        self.write('data/src/nested/api.ly', '''/// 包装值。
pub struct Box<T: Eq>(
    /// 保存的值。
    pub val value: T
) {
    pub fn read(): T { value }
    fn hidden(): T { value }
}
/// Reads the value.
///
/// ```lyra
///   read(42)
/// ```
pub fn read(value: Int = 42): Int { value }
pub fn read(value: String): String { value }
fn read(value: Bool): Bool { value }
pub enum Event {
    /// Carries a code.
    Ready(code: Int),
    Waiting
}
pub extension Label for String {
    /// Returns the label length.
    val length: Int get() { this.size }
}
/// Blocked by the ordinary comment.
// Not documentation.
pub fn noDocs(): Int { 0 }
''', '\r\n')
        self.write('data/src/nested/.macros/emit.ly', '''/// Emits a public helper.
pub fn emit(target: String, argument: String): Syntax {
    syntaxCode("/// 文档来自宏生成源码。\\npub fn generated(): Int { 7 }")
}
''')
        facade = self.root / 'facade'
        self.write('facade/src/lib.ly', '''pub import data.nested.{read as fetch, Box as Container, Label}
pub import macro data.nested.emit as make
/// Target documentation crosses a multiline macro prefix.
#make(
    export generated
)
pub fn target(): Unit {}
''')
        output = self.command(facade, '--offline').stdout
        data = json.loads(output)
        self.assertEqual(data['schemaVersion'], 2)
        self.assertEqual(self.command(facade, '--offline', '--locked').stdout, output)
        self.assertEqual([module['name'] for module in data['modules']], ['test/facade'])
        entries = target_entries(data)
        ids = [entry['id'] for entry in entries]
        self.assertEqual(ids, sorted(set(ids)))
        overloads = [entry for entry in entries if entry['name'] == 'fetch']
        self.assertEqual({entry['signature'] for entry in overloads}, {'pub fn fetch(value: Int = 42): Int', 'pub fn fetch(value: String): String'})
        documented, = [entry for entry in overloads if entry['documentation']]
        self.assertIn('```lyra\n  read(42)\n```', documented['documentation'])
        self.assertEqual(documented['parameters'][0]['default'], '42')
        self.assertEqual(documented['source']['file'], 'src/lib.ly')
        self.assertTrue(documented['originId'].startswith('test/data.nested::read:'))
        container, = [entry for entry in entries if entry['kind'] == 'struct']
        self.assertEqual(container['signature'], 'pub struct Container<T: Eq>')
        members = {entry['name']: entry for entry in entries if entry.get('ownerId') == container['id']}
        self.assertEqual(set(members), {'value', 'read', 'Container'})
        self.assertEqual(members['value']['documentation'], '保存的值。')
        self.assertEqual(members['value']['source']['file'], 'src/nested/api.ly')
        length, = [entry for entry in entries if entry['kind'] == 'property']
        self.assertEqual(length['receiver'], 'String')
        self.assertEqual((length['signature'], length['visibility']), ('val length: Int', 'public'))
        generated, = [entry for entry in entries if entry['generated']]
        self.assertEqual((generated['name'], generated['documentation']), ('generated', '文档来自宏生成源码。'))
        self.assertEqual(generated['source']['line'], 4)
        target, = [entry for entry in entries if entry['name'] == 'target']
        self.assertIn('multiline macro prefix', target['documentation'])
        macro, = [entry for entry in entries if entry['kind'] == 'macro']
        self.assertEqual(macro['signature'], '#make')
        self.assertIn('pub fn emit(', macro['implementationSignature'])
        self.assertEqual(macro['documentation'], 'Emits a public helper.')
        workspace = json.loads(self.command(self.root).stdout)
        self.assertIn('test/data.nested', {module['name'] for module in workspace['modules']})
        by_id = {entry['id']: entry for entry in target_entries(workspace)}
        self.assertEqual(by_id[documented['originId']]['name'], 'read')
        ready, = [entry for entry in by_id.values() if entry['name'] == 'Ready']
        self.assertEqual(ready['parameters'][0]['name'], 'code')
        self.assertEqual(ready['documentation'], 'Carries a code.')
        undocumented, = [entry for entry in by_id.values() if entry['name'] == 'noDocs']
        self.assertIn(undocumented['id'], workspace['missingDocumentation'])

    def test_sdk_contains_unimported_packages_builtins_and_grammar(self):
        target = self.root / '参考' / 'sdk.json'
        stdout = self.command('--stdlib').stdout
        self.assertEqual(self.command('--stdlib', '-o', target).stdout, b'')
        self.assertEqual(target.read_bytes(), stdout)
        data = json.loads(stdout)
        entries = {item['qualifiedName']: item for item in target_entries(data)}
        module_names = {module['name'] for module in data['modules']}
        standard = COMPILER.parent.parent / 'share/lyra/std'
        expected = {'std.' + folder.name for folder in standard.iterdir() if (folder / 'src').is_dir()}
        self.assertEqual(module_names, expected | {'std.meta', 'builtin'})
        self.assertFalse(data['missingDocumentation'], '\n'.join(data['missingDocumentation']))
        self.assertTrue(entries['builtin::Option.unwrap']['documentation'])
        self.assertEqual(entries['builtin::List.clear']['result'], 'Unit')
        self.assertEqual(entries['builtin::List.jsonCodec']['ownerId'], entries['builtin::List']['id'])
        self.assertEqual(entries['builtin::String.jsonCodec']['result'], 'JsonCodec<String>')
        self.assertEqual(entries['builtin::Bytes.fromHex']['parameters'][0]['type'], 'String')
        self.assertEqual(entries['builtin::Error.cause']['kind'], 'property')
        self.assertEqual(entries['builtin::syntaxDoc']['signature'], 'fn syntaxDoc(node: Syntax): String')
        self.assertEqual(entries['builtin::syntaxComment']['context'], 'macro')
        self.assertEqual(entries['builtin::ChannelReceiveResult.Received']['parameters'][0]['type'], 'T')
        self.assertTrue(entries['std.core::ResultOps.orElse']['documentation'])
        self.assertIn('```lyra', entries['std.core::OptionOps.toResult']['documentation'])
        self.assertEqual(entries['std.meta::assert']['kind'], 'expressionMacro')
        acl, = [item for item in data['entries'] if item['qualifiedName'] == 'std.os::readWindowsDacl']
        self.assertEqual([target for variant in acl['variants'] for target in variant['targets']], ['windows-x64'])
        self.assertIn('pub', data['syntax']['keywords'])
        self.assertIn('extension', data['syntax']['contextualKeywords'])
        operators = {(operator['spelling'], operator['fixity']): operator for operator in data['syntax']['operators']}
        self.assertEqual(operators['??', 'infix']['associativity'], 'right')
        self.assertEqual(operators['..<', 'infix']['associativity'], 'none')
        self.assertGreater(operators['*', 'infix']['precedence'], operators['+', 'infix']['precedence'])

    def test_operator_signatures_use_public_spelling(self):
        self.write('lyra.json', '{"name":"test/math","version":"0.1.0","kind":"lib"}')
        self.write('src/math.ly', '''pub struct Count(pub val n: Int) {
    pub fn operator +(rhs: Self): Self { Count(n + rhs.n) }
}
pub operator *(left: Int, right: Count): Count { Count(left * right.n) }
pub trait Subtractable {
    fn operator -(): Self
    fn operator -(rhs: Self): Self
}
''')
        data = json.loads(self.command(self.root).stdout)
        entries = [entry for entry in target_entries(data) if entry['name'].startswith('operator ')]
        self.assertEqual({entry['signature'] for entry in entries}, {
            'pub fn operator +(rhs: Self): Self', 'pub operator *(left: Int, right: Count): Count',
            'fn operator -(): Self', 'fn operator -(rhs: Self): Self',
        })
        self.assertTrue(all('$operator' not in entry['id'] for entry in entries))

    def test_overload_ids_follow_types_not_positions_or_parameter_spelling(self):
        self.write('lyra.json', '{"name":"test/sample","version":"0.1.0","kind":"lib"}')
        original = '''pub struct Key(pub val value: Int)
type Alias = Key
pub fn lookup<T>(input: Alias, extra: T): Int { input.value }
pub fn lookup(input: String): Int { input.size }
'''
        self.write('src/lib.ly', original)

        def overloads():
            entries = target_entries(json.loads(self.command(self.root).stdout))
            return {item['id']: item['signature'] for item in entries if item['name'] == 'lookup'}

        first = overloads()
        self.write('src/lib.ly', '\n/// More lines.\n' + original.replace('<T>', '<U>').replace(': T)', ': U)')
                   .replace('input: Alias', 'key: Key').replace('input.value', 'key.value'), '\r\n')
        second = overloads()
        self.assertEqual(len(first), 2)
        self.assertEqual(first.keys(), second.keys())
        self.assertNotEqual(first, second)

    def test_api_comparison_with_semantic_types_and_public_reexports(self):
        self.write('lyra.json', '{"name":"test/api","version":"0.1.0","kind":"lib"}')
        self.write('src/api.ly', 'pub import self.core.{fetch as lookup}\n')
        original = '''pub trait Displayable { fn render(): String }
type HiddenNumber = Int
pub enum Mode { On, Off }
pub fn fetch(value: HiddenNumber = 3): Int { value }
pub fn typeOf<T>(value: T): T { value }
pub fn same<U>(value: U): U { value }
pub fn answer(): Int { 42 }
pub fn priority(value: Int = 11): Int { value }
pub fn flag(value: Int): Int { value }
fn implementation(): Int { 42 }
'''
        self.write('src/core/lib.ly', original)
        old = self.root / 'old-api.json'
        new = self.root / 'new-api.json'
        self.command(self.root, '-o', old)
        equivalent = ('\n/// Changed documentation.\n' + original.replace('value: HiddenNumber', 'value: Int64')
                      .replace('same<U>(value: U): U', 'same<V>(value: V): V').replace('implementation(): Int { 42 }', 'implementation(): Int { 9 }'))
        self.write('src/core/lib.ly', equivalent, '\r\n')
        self.command(self.root, '-o', new)
        self.assertEqual(json.loads(self.command('--compare', old, new, '--fail-on-breaking').stdout)['changes'], [])

        changed = (equivalent.replace('fetch(value: Int64 = 3): Int { value }', 'fetch(key: Int): Int { key }')
                   .replace('typeOf<T>', 'typeOf<T: Displayable>')
                   .replace('pub trait Displayable { fn render(): String }', 'pub trait Displayable { fn render(): String; fn describe(): String }')
                   .replace('On, Off', 'On, Off, Auto').replace('answer(): Int { 42 }', 'answer(): Bool { true }')
                   .replace('priority(value: Int = 11)', 'priority(value: Int = 12)'))
        self.write('src/core/lib.ly', changed + 'pub fn flag(value: String): Int { value.size }\npub fn extra(): Unit {}\n')
        self.command(self.root, '-o', new)
        compared = self.command('--compare', old, new, '--fail-on-breaking', ok=False)
        self.assertEqual(compared.returncode, 1)
        report = json.loads(compared.stdout)
        self.assertTrue(report['breaking'])
        self.assertEqual(report, json.loads(self.command('--compare', old, new).stdout))
        self.assertEqual({item['target'] for item in report['changes']}, {'windows-x64', 'linux-x64', 'linux-arm64'})
        changes = {item['name']: (item['impact'], {reason['code'] for reason in item['reasons']}) for item in report['changes']}
        rename = ('breaking', {'parameter-renamed', 'default-removed'})
        self.assertEqual(changes, {
            'test/api::lookup': rename,
            'test/api.core::fetch': rename,
            'test/api.core::typeOf': ('breaking', {'constraints-tightened'}),
            'test/api.core::Mode.Auto': ('breaking', {'enum-case-added'}),
            'test/api.core::Displayable.describe': ('breaking', {'trait-requirement-added'}),
            'test/api.core::answer': ('breaking', {'result-type-changed'}),
            'test/api.core::priority': ('review', {'default-value-changed'}),
            'test/api.core::flag': ('review', {'overload-added'}),
            'test/api.core::extra': ('compatible', {'added'}),
        })

    def test_api_comparison_rejects_an_incomplete_snapshot(self):
        invalid = self.write('reference.json', '{"schemaVersion":1,"entries":[]}')
        result = self.command('--compare', invalid, invalid, '--diagnostics=json', ok=False)
        self.assertEqual(result.stdout, b'')
        self.assertEqual(json.loads(result.stderr)[0]['code'], 'LYC0004')

    def test_target_variants_and_target_specific_comparison(self):
        self.write('lyra.json', '{"name":"test/api","version":"0.1.0","kind":"lib",'
                   '"generate":{"legacy":{"tool":"generator","cfg":"false","outputs":["src/.expressions/"]}}}')
        self.write('src/.expressions/legacy.ly', 'stale generated macro')
        source = '''/// Windows result.
[cfg(windows)] pub fn value(): Int { 1 }
/// Unix result.
[cfg(unix)] pub fn value(): String { "hi" }
[cfg(windows)] pub fn windowsOnly(): Int { 2 }
'''
        self.write('src/lib.ly', source)
        old = self.root / 'old.json'
        new = self.root / 'new.json'
        self.command(self.root, '-o', old)
        document = json.loads(old.read_bytes())
        entry, = [item for item in document['entries'] if item['name'] == 'value']
        win, unix = entry['variants']
        self.assertEqual((win['targets'], win['documentation'], win['source']['line']), (['windows-x64'], 'Windows result.', 2))
        self.assertEqual((unix['targets'], unix['documentation'], unix['source']['line']), (['linux-x64', 'linux-arm64'], 'Unix result.', 4))
        self.write('src/lib.ly', source.replace('value(): Int { 1 }', 'value(): Bool { true }'))
        self.command(self.root, '-o', new)
        change, = json.loads(self.command('--compare', old, new, '--fail-on-breaking', ok=False).stdout)['changes']
        self.assertEqual((change['target'], change['name']), ('windows-x64', 'test/api::value'))
        subset = json.loads(self.command(self.root, '--target', 'linux-x64', '--target', 'linux-arm64').stdout)
        self.assertEqual(subset['targets'], ['linux-x64', 'linux-arm64'])
        self.assertEqual([item['name'] for item in subset['entries']], ['value'])
        self.write('src/lib.ly', source.replace('{ 1 }', '{ missing() }'))
        previous = new.read_bytes()
        result = self.command(self.root, '-o', new, '--diagnostics=json', ok=False)
        self.assertIn('windows-x64', json.loads(result.stderr)[0]['message'])
        self.assertEqual(new.read_bytes(), previous)

    def test_failed_check_keeps_previous_output_and_emits_diagnostics(self):
        self.write('lyra.json', '{"name":"test/broken","version":"0.1.0","kind":"lib"}')
        source = self.write('src/lib.ly', 'pub fn bad(): Int { "str" }\n')
        target = self.write('existing.json', '{"previous":true}\n')
        result = self.command(self.root, '-o', target, '--diagnostics=json', ok=False)
        self.assertEqual(result.stdout, b'')
        self.assertEqual({item['code'] for item in json.loads(result.stderr)}, {'LYT0001'})
        self.assertEqual(target.read_bytes(), b'{"previous":true}\n')
        self.write('src/lib.ly', 'pub fn good(): Int { 42 }\n')
        result = self.command(self.root, '-o', source, '--diagnostics=json', ok=False)
        self.assertEqual(json.loads(result.stderr)[0]['code'], 'LYI0001')
        self.assertIn(b'pub fn good', source.read_bytes())


if __name__ == '__main__':
    unittest.main()
