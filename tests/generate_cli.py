import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

from lsp_cli import COMPILER, document_request, position_at, run_server, uri

PAYLOAD = Path(sys.argv.pop(1)).resolve()


class Generate(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.package = self.root / 'app with spaces'
        (self.package / 'src').mkdir(parents=True)
        (self.package / 'inputs').mkdir()
        (self.package / 'tools').mkdir()
        self.source = self.package / 'src/main.ly'
        self.source.write_text('''import generated("api") self.generated.api.{generatedValue}
const asset: String = #embed("site/content.txt")
pub fn result(): String { generatedValue() + asset }
fn main(): Unit { print(result()) }
''', encoding='utf-8')
        self.outside = self.root / 'outside.txt'
        self.outside.write_text('unavailable to the task', encoding='utf-8')
        tool = 'tools/generator' + PAYLOAD.suffix
        shutil.copy2(PAYLOAD, self.package / tool)
        self.input = self.package / 'inputs/schema.txt'
        self.input.write_text('once', encoding='ascii')
        self.output = self.package / 'src/generated/api/client.ly'
        self.asset = self.package / 'site/content.txt'
        self.record = self.package / 'lyra.generated.json'
        self.env = {**os.environ, 'LYRA_CACHE': str(self.root / 'cache'), 'LYRA_GENERATOR_TEST_VALUE': 'sandbox smoke test'}
        self.manifest = {'name': 'test/generation', 'version': '1.0.0', 'generate': {'api': {
            'tool': tool,
            'args': ['inputs/schema.txt', 'src/generated/api', 'site/content.txt', 'maps/api.json', str(self.outside), 'argument with spaces and "quotes"'],
            'inputs': ['inputs/schema.txt'], 'outputs': ['src/generated/api/', 'site/content.txt', 'maps/api.json'],
            'sourceMap': 'maps/api.json',
        }}}
        self.write_manifest()

    def write_manifest(self):
        (self.package / 'lyra.json').write_text(json.dumps(self.manifest), encoding='utf-8')

    def cli(self, *args, good=True):
        result = subprocess.run([COMPILER, *args], cwd=self.package, env=self.env, capture_output=True, text=True, encoding='utf-8', timeout=60)
        self.assertEqual(result.returncode == 0, good, result.stdout + result.stderr)
        return result

    def plan(self, *args):
        result = self.cli('generate', *args, '--plan')
        return [item for digest in re.findall(r'--allow ([0-9a-f]{64})', result.stdout) for item in ('--allow', digest)]

    def test_generation_uses_declared_inputs_and_preserves_previous_success(self):
        self.assertIn('LYGEN0002', self.cli('check', self.package, good=False).stderr)
        self.assertFalse(self.output.exists())
        self.assertIn('LYGEN0003', self.cli('generate', 'api', good=False).stderr)
        self.assertFalse(self.output.exists())
        authorization = self.plan('api')
        self.cli('generate', 'api', *authorization)
        previous = self.output.read_bytes(), self.asset.read_bytes(), self.record.read_bytes()
        self.assertEqual(self.cli('run', self.package).stdout.strip(), 'onceonce')
        record = json.loads(self.record.read_text(encoding='utf-8'))['tasks']['api']
        self.assertEqual(record['sha256'], hashlib.sha256(PAYLOAD.read_bytes()).hexdigest())
        self.input.write_text('fail', encoding='ascii')
        self.assertIn('LYGEN0002', self.cli('build', self.package, good=False).stderr)
        self.assertIn('LYGEN0002', self.cli('pack', self.package, good=False).stderr)
        failed = self.cli('generate', 'api', *authorization, good=False).stderr
        self.assertIn('LYGEN0005', failed)
        self.assertIn('requested generator failure', failed)
        self.assertEqual((self.output.read_bytes(), self.asset.read_bytes(), self.record.read_bytes()), previous)
        self.input.write_text('twice', encoding='ascii')
        self.cli('generate', 'api', *authorization)
        self.assertEqual(self.cli('run', self.package).stdout.strip(), 'twicetwice')
        self.output.write_text('pub fn generatedValue(): String { "changed by hand" }\n', encoding='utf-8')
        self.assertIn('LYGEN0002', self.cli('check', self.package, good=False).stderr)
        self.record.write_text('{broken', encoding='ascii')
        self.cli('generate', 'api', *authorization)
        self.assertEqual(self.cli('run', self.package).stdout.strip(), 'twicetwice')

    def test_conditional_tasks_hide_stale_outputs_and_select_cached_inputs(self):
        self.manifest['cfg'] = {'generatedApi': False}
        self.manifest['generate']['api']['cfg'] = 'generatedApi'
        self.write_manifest()
        self.source.write_text('''[cfg(generatedApi)] import generated("api") self.generated.api.{generatedValue}
fn main(): Unit {
    print(#if(generatedApi) { generatedValue() } else { "off" })
}
''', encoding='utf-8')
        self.assertEqual(self.plan(), [])
        self.assertEqual(self.cli('run', self.package).stdout.strip(), 'off')
        enabled = ['--cfg', 'generatedApi=true']
        self.assertIn('LYGEN0002', self.cli('build', self.package, *enabled, good=False).stderr)
        self.cli('generate', *enabled, *self.plan(*enabled))
        self.assertEqual(self.cli('run', self.package, *enabled).stdout.strip(), 'once')
        self.output.write_text('invalid stale source', encoding='utf-8')
        self.assertEqual(self.cli('run', self.package).stdout.strip(), 'off')
        self.assertIn('LYGEN0002', self.cli('run', self.package, *enabled, good=False).stderr)
        self.source.write_text('''const content: String = #embed("site/content.txt")
fn main(): Unit { print(content) }
''', encoding='utf-8')
        error = self.cli('check', self.package, good=False).stderr
        self.assertIn('LYGEN0001', error)
        self.assertIn('cfg: generatedApi', error)

        api = self.manifest['generate']['api']
        self.manifest['generate']['consumer'] = {
            'tool': api['tool'], 'inputs': ['site/content.txt'], 'outputs': ['site/consumer.txt'],
        }
        self.write_manifest()
        error = self.cli('generate', '--plan', good=False).stderr
        self.assertIn('consumer', error)
        self.assertIn('cfg: generatedApi', error)

    def test_import_marker_and_published_source_work_without_a_generator(self):
        self.cli('generate', *self.plan())
        original = self.source.read_text(encoding='utf-8')
        self.source.write_text(original.replace('generated("api") ', ''), encoding='utf-8')
        self.assertIn('import generated("api")', self.cli('check', self.package, good=False).stderr)
        self.source.write_text(original.replace('generated("api")', 'generated("bad")'), encoding='utf-8')
        self.assertIn('LYGEN0001', self.cli('check', self.package, good=False).stderr)
        self.source.write_text(original, encoding='utf-8')
        self.manifest['kind'] = 'lib'
        self.write_manifest()
        registry = self.root / 'registry'
        self.cli('pack', self.package, '--registry', registry)
        self.input.unlink()
        (self.package / self.manifest['generate']['api']['tool']).unlink()
        app = self.root / 'consumer'
        (app / 'src').mkdir(parents=True)
        (app / 'lyra.json').write_text(json.dumps({'name': 'test/consumer', 'version': '1.0.0',
            'dependencies': {'lib': {'name': 'test/generation', 'version': '1.0.0', 'registry': str(registry)}}}), encoding='utf-8')
        (app / 'src/main.ly').write_text('import lib.{result}\nfn main(): Unit { print(result()) }\n', encoding='utf-8')
        self.assertEqual(self.cli('run', app).stdout.strip(), 'onceonce')
        self.assertEqual(self.cli('run', app, '--locked', '--offline').stdout.strip(), 'onceonce')

    def test_generation_source_maps_editor_and_published_inputs(self):
        task = self.manifest['generate']['api']
        task['inputs'].append('.verified')
        task['publishInputs'] = task['inputs'].copy()
        (self.package / '.verified').write_bytes(b'published input')
        task['toolDigests'] = {
            'windows-x64': hashlib.sha256(PAYLOAD.read_bytes()).hexdigest(),
            'linux-x64': hashlib.sha256(PAYLOAD.read_bytes()).hexdigest(),
            'linux-arm64': hashlib.sha256(PAYLOAD.read_bytes()).hexdigest(),
        }
        self.manifest['kind'] = 'lib'
        self.write_manifest()
        self.cli('generate', *self.plan())
        text = self.source.read_text(encoding='utf-8')
        use = position_at(text, text.index('generatedValue()'))
        request = [document_request(2, self.source, 'definition', position=use),
                   document_request(3, self.source, 'lyraGenerationOrigin', position=use)]
        results = {item['id']: item['result'] for item in run_server([(self.source, text)], request) if 'result' in item}
        self.assertEqual(results[2][0]['uri'], uri(self.output))
        self.assertEqual(results[3]['task'], 'api')
        self.assertEqual(results[3]['location'], {'path': 'inputs/schema.txt', 'line': 1, 'uri': uri(self.input)})

        self.source.write_text('pub ' + text, encoding='utf-8')
        registry = self.root / 'registry'
        self.cli('pack', self.package, '--registry', registry)
        consumer = self.root / 'consumer'
        (consumer / 'src').mkdir(parents=True)
        (consumer / 'lyra.json').write_text(json.dumps({'name': 'test/published-mappings', 'version': '1.0.0',
            'dependencies': {'lib': {'name': 'test/generation', 'version': '1.0.0', 'registry': str(registry)}}}), encoding='utf-8')
        source = consumer / 'src/main.ly'
        client = 'import lib.{generatedValue}\nfn main(): Unit { print(generatedValue()) }\n'
        source.write_text(client, encoding='utf-8')
        self.env['LYRA_CACHE'] = str(consumer / 'cache')
        self.cli('fetch', consumer)
        self.assertEqual(json.loads(self.cli('cache', 'verify', '--json').stdout), {'checked': 1, 'invalid': []})
        origin = document_request(2, source, 'lyraGenerationOrigin', position=position_at(client, client.index('generatedValue()')))
        result = next(item['result'] for item in run_server([(source, client)], [origin]) if item.get('id') == 2)
        self.assertEqual(result['location']['path'], 'inputs/schema.txt')
        self.assertTrue(result['location']['uri'].endswith('/inputs/schema.txt'))
        published = next(item for item in result['inputs'] if item['path'] == '.verified')
        self.assertTrue(published['uri'].endswith('/.verified'))

    def test_tasks_follow_dependencies(self):
        task = self.manifest['generate']['api']
        after = dict(task)
        after.update(inputs=['site/content.txt'], outputs=['src/derived/api/', 'site/final.txt', 'maps/derived.json'], sourceMap='maps/derived.json')
        after['args'] = ['site/content.txt', 'src/derived/api', 'site/final.txt', 'maps/derived.json', *task['args'][4:]]
        self.manifest['generate']['after'] = after
        self.write_manifest()
        self.assertIn('生成任务 api', self.cli('generate', 'after', *self.plan('after'), good=False).stderr)
        self.cli('generate', *self.plan())
        self.assertEqual((self.package / 'site/final.txt').read_text(encoding='ascii'), 'once')
        self.cli('check', self.package)


if __name__ == '__main__':
    unittest.main()
