import base64
from concurrent.futures import ThreadPoolExecutor
from email import policy
from email.parser import BytesParser
from email.utils import formatdate
import functools
import hashlib
import http.server
import json
import os
from pathlib import Path
import secrets
import stat
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from urllib.parse import parse_qs, urlsplit

from tls_fixture import OPENSSL


COMPILER = Path(sys.argv.pop(1)).resolve()


class RegistryHandler(http.server.SimpleHTTPRequestHandler):
    def do_GET(self):
        self.server.requests.append(self.path)
        path = Path(self.translate_path(self.path))
        if path.suffix == '.json' and path.is_file():
            body = path.read_bytes()
            etag = '"' + hashlib.sha256(body).hexdigest() + '"'
            reused = self.headers.get('If-None-Match') == etag
            self.server.revalidated += int(reused)
            self.send_response(304 if reused else 200)
            self.send_header('ETag', etag)
            if not reused:
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            if not reused:
                self.wfile.write(body)
            return
        super().do_GET()

    def log_message(self, format, *args):
        pass


class ApiRegistryHandler(RegistryHandler):
    discovery = '/.well-known/lyra-registry.json'
    write_token = 'fixture-writer'
    readers = {'fixture-reader-a', 'fixture-reader-b', write_token}

    def reply(self, status, data, headers=None):
        body = json.dumps(data).encode('utf-8')
        self.send_response(status)
        self.send_header('Content-Type', 'application/problem+json' if status >= 400 else 'application/json')
        self.send_header('Content-Length', str(len(body)))
        for name, value in (headers or {}).items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def problem(self, status, code, headers=None):
        self.reply(status, dict(type=f'https://fixture.invalid/{code}', title=code, status=status, code=code,
                                instance=self.path, detail=code), headers)

    def authorized(self, allowed):
        auth = self.headers.get('Authorization')
        if not auth:
            self.problem(401, 'authentication_required', {'WWW-Authenticate': 'Bearer'})
        elif auth.removeprefix('Bearer ') not in allowed:
            self.problem(403, 'forbidden')
        else:
            return True
        return False

    def search_items(self):
        for path in (Path(self.directory) / 'packages').glob('*/*.json'):
            summary = json.loads(path.read_bytes())
            latest = next((version for version in reversed(summary['versions']) if version['status'] == 'active'), None)
            if latest is None:
                continue
            release = json.loads((path.with_suffix('') / f"{latest['version']}.json").read_bytes())
            yield dict(release.get('display', {}), name=summary['name'], updatedAt=summary['updatedAt'],
                       latest=dict(version=latest['version'], status='active'),
                       publisher=dict(handle=summary['name'].split('/')[0]))

    def search(self, query):
        self.server.queries.append(query)
        text = query.get('q', [''])[0]
        sort = query.get('sort', ['relevance'])[0]
        if not text and sort == 'relevance':
            sort = 'recent'
        filters = {name: set(query.get(name, ())) for name in ('keyword', 'license', 'publisher')}
        filters['keyword'] = {keyword.casefold() for keyword in filters['keyword']}
        if sort not in {'relevance', 'recent', 'name'} or set(query) - {'q', 'sort', 'limit', 'cursor', *filters}:
            self.problem(400, 'registry_invalid')
            return
        limit = int(query.get('limit', ['20'])[0])
        binding = (text, limit, sort, filters)
        cursor = query.get('cursor', [''])[0]
        offset = 0
        if cursor:
            saved = self.server.search_cursors.get(cursor)
            if saved is None or saved[0] != binding:
                self.problem(400, 'invalid_cursor')
                return
            offset = saved[1]

        text = text.casefold()
        matches = []
        for item in self.search_items():
            keywords = {word.casefold() for word in item.get('keywords', ())}
            if filters['keyword'] and filters['keyword'].isdisjoint(keywords):
                continue
            if filters['license'] and item.get('license') not in filters['license']:
                continue
            if filters['publisher'] and item['publisher']['handle'] not in filters['publisher']:
                continue
            name = item['name']
            rank = 0
            if text:
                if text == name:
                    rank = 4
                elif name.startswith(text):
                    rank = 3
                elif any(text in keyword for keyword in keywords):
                    rank = 2
                elif text in name or text in item.get('description', '').casefold():
                    rank = 1
                else:
                    continue
            matches.append((item, rank))
        matches.sort(key=lambda match: match[0]['name'])
        if sort != 'name':
            matches.sort(key=lambda match: (match[1] if sort == 'relevance' else 0, match[0]['updatedAt']), reverse=True)
        end = offset + limit
        next_cursor = None
        if end < len(matches):
            next_cursor = '+/' + secrets.token_urlsafe(16) + '='
            self.server.search_cursors[next_cursor] = (binding, end)
        self.reply(200, dict(items=[item for item, _ in matches[offset:end]], nextCursor=next_cursor))

    def do_GET(self):
        url = urlsplit(self.path)
        if url.path == '/v1/me':
            if self.authorized(self.readers):
                self.reply(200, dict(account=dict(handle='acme'), capabilities=['read', 'publish', 'yank'],
                                     scopes=['acme'], admin=True))
        elif url.path == '/v1/search':
            if self.server.restricted and not self.authorized(self.readers):
                return
            if not self.server.restricted and self.headers.get('Authorization'):
                self.problem(400, 'credential_forwarded')
                return
            self.search(parse_qs(url.query, keep_blank_values=True))
        else:
            if self.path != self.discovery and self.server.restricted and not self.authorized(self.readers):
                return
            if self.path == self.discovery and self.headers.get('Authorization'):
                self.problem(400, 'credential_forwarded')
                return
            super().do_GET()

    def do_PUT(self):
        body = self.rfile.read(int(self.headers['Content-Length']))
        if not self.authorized({self.write_token}):
            return
        headers = f'Content-Type: {self.headers["Content-Type"]}\r\nMIME-Version: 1.0\r\n\r\n'.encode('ascii')
        message = BytesParser(policy=policy.default).parsebytes(headers + body)
        parts = {part.get_param('name', header='Content-Disposition'): part.get_payload(decode=True)
                 for part in message.iter_parts()}
        self.server.uploads.append(parts)
        if len(self.server.uploads) == 1:
            self.problem(429, 'rate_limited', {'Retry-After': '0'})
            return
        if parts != self.server.uploads[0]:
            self.problem(409, 'version_exists')
            return
        self.reply(201 if len(self.server.uploads) == 2 else 200,
                   dict(name='acme/notes', version='1.0.0', sha256=hashlib.sha256(parts['artifact']).hexdigest()))

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', '0')))
        if not self.authorized({self.write_token}):
            return
        self.server.actions.append((self.path, json.loads(body) if body else None))
        self.reply(200, {'status': 'banned' if self.path.endswith('/ban') else 'active'})


class Packages(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.registry = self.root / 'registry'
        self.cache = self.root / 'cache'
        self.env = {**os.environ, 'LYRA_CACHE': str(self.cache), 'NO_PROXY': '127.0.0.1', 'no_proxy': '127.0.0.1'}
        for name in ('LYRA_REGISTRY_SOURCE', 'LYRA_REGISTRY_TOKEN'):
            self.env.pop(name, None)
        self.env.update(LOCALAPPDATA=str(self.root / 'appdata'), XDG_CACHE_HOME=str(self.root / 'private-cache'),
                        XDG_CONFIG_HOME=str(self.root / 'private-config'))

    def cli(self, *args, good=True, env=None, stdin=None, cwd=None):
        result = subprocess.run([COMPILER, *args], capture_output=True, text=True, env=env or self.env,
                                timeout=45, cwd=cwd or self.root, input=stdin)
        if good:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

    def pkg(self, directory, name, version='1.0.0', deps=None, **fields):
        root = self.root / directory
        (root / 'src').mkdir(parents=True, exist_ok=True)
        (root / 'src/main.ly').write_text('fn main(): Unit { print(42) }\n')
        (root / 'lyra.json').write_text(json.dumps(dict(name=name, version=version, dependencies=deps or {}, **fields)))
        return root

    def publish(self, name, ver, deps=None):
        root = self.pkg('producer/' + name, name, ver, deps)
        self.cli('pack', root, '--registry', self.registry)
        return root

    def dep(self, name, version, registry=None):
        return dict(name=name, version=version, registry=str(registry or self.registry))

    def locked(self, root, name):
        entries = json.loads((root / 'lyra.lock').read_text())['packages']
        return next(entry for entry in entries if entry['name'] == name)

    def serve(self, handler=RegistryHandler, *, restricted=False, search=None):
        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), functools.partial(handler, directory=self.registry))
        server.requests, server.queries, server.uploads, server.actions = [], [], [], []
        server.search_cursors = {}
        server.revalidated, server.restricted = 0, restricted
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        self.addCleanup(lambda: (server.shutdown(), thread.join(), server.server_close()))
        base = f'http://127.0.0.1:{server.server_port}'
        if handler is ApiRegistryHandler:
            discovery = self.registry / '.well-known/lyra-registry.json'
            document = json.loads(discovery.read_bytes())
            document.update(write={'api': base + '/v1'}, capabilities=['publish', 'yank', 'ban', 'search'],
                            access='restricted' if restricted else 'public')
            if search is not None:
                document['search'] = search
            discovery.write_text(json.dumps(document))
        return server, base

    def search_release(self, name, version='1.0.0', *, status='active', updated='2026-11-30T12:00:00Z', **display):
        self.publish(name, version)
        path = self.registry / 'packages' / name
        summary_path = path.with_suffix('.json')
        summary = json.loads(summary_path.read_bytes())
        summary['updatedAt'] = updated
        record = next(entry for entry in summary['versions'] if entry['version'] == version)
        record['status'] = status
        if status == 'yanked':
            record['yankedAt'] = updated
        elif status == 'banned':
            record.update(bannedAt=updated, banReason='fixture')
        summary_path.write_text(json.dumps(summary))
        version_path = path / f'{version}.json'
        release = json.loads(version_path.read_bytes())
        release['display'] = display
        version_path.write_text(json.dumps(release))

    def test_new_deterministic_pack_and_immutable_release(self):
        root = self.root / 'library with space'
        self.cli('new', root, '--lib', '--name', 'acme/notes')
        self.assertIn('pub fn', (root / 'src/lib.ly').read_text())
        manifest = json.loads((root / 'lyra.json').read_text())
        self.assertEqual((manifest['name'], manifest['kind']), ('acme/notes', 'lib'))
        self.cli('new', root, '--name', 'acme/changed', good=False)
        binary = root / 'src/data.bin'
        binary.write_bytes(bytes(range(256)))
        output = self.root / 'release1.lypkg'
        self.cli('pack', root, '-o', output)
        (root / '.env').write_text('private-local-setting')
        (root / 'unused.o').write_bytes(b'not a source')
        self.cli('pack', root, '-o', self.root / 'release2.lypkg')
        self.assertEqual(output.read_bytes(), (self.root / 'release2.lypkg').read_bytes())
        self.assertNotIn(b'private-local-setting', output.read_bytes())
        self.cli('pack', root, '--registry', self.registry)
        index = self.registry / 'packages/acme/notes.json'
        digest = json.loads(index.read_text())['versions'][0]['sha256']
        self.assertEqual(hashlib.sha256(output.read_bytes()).hexdigest(), digest)
        before = index.read_bytes()
        self.cli('pack', root, '--registry', self.registry)
        self.assertEqual(index.read_bytes(), before)
        binary.write_bytes(b'changed source')
        self.assertIn('version_exists', self.cli('pack', root, '--registry', self.registry, good=False).stderr)
        self.assertEqual(index.read_bytes(), before)
        binary.unlink()
        binary.symlink_to(root / '.env')
        self.assertIn('LYK0001', self.cli('pack', root, good=False).stderr)

    def test_manifest_uses_strict_json_and_package_coordinates(self):
        root = self.root / 'hello'
        self.cli('new', root)
        manifest = root / 'lyra.json'
        self.assertEqual(json.loads(manifest.read_bytes())['name'], 'local/hello')
        valid = b'{"name":"acme/hello-world","version":"1.2.3-rc.1","extension":[-1,0,1.25,2e+1]}'
        manifest.write_bytes(valid)
        self.cli('lock', root, '--offline')
        original = (root / 'lyra.lock').read_bytes()
        malformed = (
            b'\xef\xbb\xbf' + valid,
            valid.replace(b'"name"', b'name'),
            valid.replace(b'"acme/hello-world"', b"'acme/hello-world'"),
            valid.replace(b'"extension"', b'/* note */ "extension"'),
            valid.replace(b']}', b'],}'),
            valid.replace(b']}', b',]}'),
            valid.replace(b'1.25', b'01'),
            valid.replace(b'1.25', b'+1'),
            valid.replace(b'1.25', b'.1'),
            valid.replace(b'1.25', b'1.'),
            valid.replace(b'1.25', b'"\xff"'),
            valid.replace(b'"extension"', b'"name":"acme/other","extension"'),
            valid.replace(b'acme/hello-world', b'hello'),
            valid.replace(b'acme/hello-world', b'Acme/hello-world'),
            valid.replace(b'acme/hello-world', b'acme/hello-'),
            valid.replace(b'1.2.3-rc.1', b'1.2.3+build'),
            valid.replace(b'1.2.3-rc.1', b'1.2.3-01'),
        )
        for contents in malformed:
            with self.subTest(contents=contents):
                manifest.write_bytes(contents)
                self.assertIn('LYK0001', self.cli('lock', root, '--offline', good=False).stderr)
                self.assertEqual((root / 'lyra.lock').read_bytes(), original)

    def test_local_workspace_lock_refresh_and_cycles(self):
        workspace = self.root / 'workspace'
        app = self.pkg('workspace/app', 'acme/app', deps={'cfg': {'name': 'acme/cfg', 'path': '../cfg', 'version': '^1.0.0'}})
        cfg = self.pkg('workspace/cfg', 'acme/cfg')
        (workspace / 'lyra.json').write_text('{"workspace": {"members": ["app", "cfg"]}}\n')
        self.assertIn('LYK0003', self.cli('fetch', app, '--locked', good=False).stderr)
        self.cli('lock', app, '--offline')
        self.assertFalse((app / 'lyra.lock').exists())
        entry = self.locked(workspace, 'acme/cfg')
        self.assertEqual(self.locked(workspace, 'acme/app')['dependencies'], [entry['id']])
        previous = (workspace / 'lyra.lock').read_bytes()
        (cfg / 'src/main.ly').write_text('fn new_content(): Int { 9 }')
        self.cli('fetch', workspace, '--locked', '--offline')
        self.assertEqual((workspace / 'lyra.lock').read_bytes(), previous)
        self.pkg('workspace/cfg', 'acme/cfg', '1.1.0')
        self.assertIn('LYK0003', self.cli('lock', app, '--locked', good=False).stderr)
        self.cli('lock', workspace)
        self.assertEqual(self.locked(workspace, 'acme/cfg')['version'], '1.1.0')
        self.assertIn('LYK0001', self.cli('pack', app, good=False).stderr)
        self.pkg('workspace/cfg', 'acme/cfg', deps={'app': {'name': 'acme/app', 'path': '../app', 'version': '1.0.0'}})
        error = self.cli('lock', workspace, good=False).stderr
        self.assertIn('LYK0002', error)
        self.assertIn('acme/cfg', error)
        self.assertIn('acme/app', error)

    def test_format_three_is_deterministic_and_locked_checks_the_whole_graph(self):
        app = self.pkg('app', 'acme/app')
        lockfile = app / 'lyra.lock'
        lockfile.write_text('{"format":2,"members":[],"packages":[]}')
        self.assertIn('LYK0012', self.cli('lock', app, good=False).stderr)
        self.assertEqual(json.loads(lockfile.read_bytes())['format'], 2)
        lockfile.unlink()
        self.cli('lock', app)
        original = lockfile.read_bytes()
        graph = json.loads(original)
        self.assertEqual(graph['members'], [{'path': '.', 'id': 'path:.|acme/app'}])
        self.assertEqual(graph['packages'][0]['manifestSha256'], hashlib.sha256((app / 'lyra.json').read_bytes()).hexdigest())
        lockfile.unlink()
        self.cli('lock', app)
        self.assertEqual(lockfile.read_bytes(), original)
        graph['packages'].append({**graph['packages'][0], 'source': 'path:other', 'id': 'path:other|acme/app'})
        lockfile.write_text(json.dumps(graph))
        self.assertIn('LYK0003', self.cli('lock', app, '--locked', good=False).stderr)
        lockfile.write_bytes(original)
        manifest = app / 'lyra.json'
        manifest.write_bytes(manifest.read_bytes() + b'\n')
        self.assertIn('LYK0003', self.cli('lock', app, '--locked', good=False).stderr)
        self.assertEqual(lockfile.read_bytes(), original)

    def test_add_and_remove_workspace_member_with_alias_collisions(self):
        self.publish('other/my-tool', '1.0.0')
        self.publish('acme/my-tool', '1.2.0')
        self.publish('acme/my-tool', '2.0.0-rc.1')
        self.publish('zed/my-tool', '1.0.0')
        _, base = self.serve()
        self.cli('config', 'set', 'registry', base)
        app = self.pkg('workspace/app', 'acme/app',
                       deps={'my_tool': self.dep('other/my-tool', '1.0.0', base),
                             'acme_my_tool': self.dep('zed/my-tool', '1.0.0', base)})
        library = self.pkg('local-lib', 'acme/config', '0.2.1')
        self.pkg('workspace/other', 'acme/other')
        ws = app.parent
        (ws / 'lyra.json').write_text('{"workspace":{"members":["other","app"]}}')
        manifest = app / 'lyra.json'
        original = manifest.read_bytes()
        error = self.cli('add', 'acme/my-tool', '--package', 'app', cwd=ws, good=False)
        self.assertIn('LYK0008', error.stderr)
        self.assertEqual(manifest.read_bytes(), original)
        self.assertFalse((ws / 'lyra.lock').exists())
        added = self.cli('add', 'acme/my-tool', '--package', 'app', '--as', 'tool', '--json',
                         '--diagnostics=json', cwd=ws)
        self.assertEqual(json.loads(added.stdout)['import'], 'import tool')
        declarations = json.loads(manifest.read_bytes())['dependencies']
        self.assertEqual(declarations['tool'], self.dep('acme/my-tool', '^1.2.0', base))
        self.cli('check', app, '--locked', '--offline')
        self.cli('remove', 'acme_my_tool', cwd=app)
        added = self.cli('add', 'acme/my-tool', '--exact', cwd=app)
        self.assertIn('as tool', added.stdout)
        self.assertEqual(json.loads(manifest.read_bytes())['dependencies']['tool']['version'], '1.2.0')
        self.cli('add', 'acme/my-tool', '--as', 'alternative', '--no-fetch', cwd=app)
        self.assertIn('LYK0008', self.cli('remove', 'acme/my-tool', cwd=app, good=False).stderr)
        self.cli('remove', 'alternative', '--offline', cwd=app)
        self.cli('add', '--path', library, '--as', 'cfg', '--no-fetch', cwd=app)
        self.assertEqual(json.loads(manifest.read_bytes())['dependencies']['cfg']['path'], '../../local-lib')
        self.cli('remove', 'cfg', cwd=app)
        self.assertFalse(any(node['name'] == 'acme/config' for node in json.loads((ws / 'lyra.lock').read_bytes())['packages']))
        self.assertEqual(self.cli('add', 'acme/my-tool', '--offline', cwd=app, good=False).returncode, 2)

    def test_download_failure_after_add_preserves_the_resolved_pair(self):
        self.publish('acme/notes', '1.0.0')
        _, base = self.serve()
        app = self.pkg('app', 'acme/app')
        artifact, = (self.registry / 'artifacts').glob('*.lypkg')
        contents = artifact.read_bytes()
        artifact.unlink()
        result = self.cli('add', 'acme/notes', '--registry', base, cwd=app, good=False)
        self.assertIn('lyra fetch', result.stderr)
        before = (app / 'lyra.lock').read_bytes()
        self.assertEqual(json.loads((app / 'lyra.json').read_bytes())['dependencies']['notes']['version'], '^1.0.0')
        self.cli('lock', '--locked', cwd=app)
        artifact.write_bytes(contents)
        self.cli('fetch', cwd=app)
        self.assertEqual((app / 'lyra.lock').read_bytes(), before)
        self.cli('build', app, '--locked', '--offline')

    @unittest.skipUnless(os.name == 'nt', 'requires Windows sharing modes')
    def test_manifest_rolls_back_when_lock_replacement_fails(self):
        import ctypes
        from ctypes import wintypes

        app = self.pkg('app', 'acme/app')
        library = self.pkg('library', 'acme/library')
        self.cli('lock', app)
        lock = app / 'lyra.lock'
        manifest = app / 'lyra.json'
        before = manifest.read_bytes(), lock.read_bytes()
        kernel = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel.CreateFileW.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
        kernel.CreateFileW.restype = wintypes.HANDLE
        kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
        handle = kernel.CreateFileW(str(lock), 0x80000000, 3, None, 3, 0, None)
        self.assertNotEqual(handle, ctypes.c_void_p(-1).value)
        try:
            failed = self.cli('add', '--path', library, '--no-fetch', '--diagnostics=json', cwd=app, good=False)
            self.assertEqual(json.loads(failed.stderr)[0]['code'], 'LYK0006')
            self.assertEqual((manifest.read_bytes(), lock.read_bytes()), before)
        finally:
            kernel.CloseHandle(handle)
        self.assertFalse((app / '.lyra/dependency-transaction.json').exists())
        self.cli('add', '--path', library, '--no-fetch', cwd=app)
        self.cli('lock', '--locked', cwd=app)

    def test_recover_interrupted_manifest_and_lock_write(self):
        app = self.pkg('app', 'acme/app')
        self.cli('lock', app)
        lock, manifest = app / 'lyra.lock', app / 'lyra.json'
        old_lock, old_manifest = lock.read_bytes(), manifest.read_bytes()
        attempted = old_manifest + b'\n'
        journal = app / '.lyra/dependency-transaction.json'
        journal.write_text(json.dumps(dict(member='.', oldManifest=old_manifest.decode(), oldLock=old_lock.decode(),
                                           newManifestSha256=hashlib.sha256(attempted).hexdigest(),
                                           newLockSha256=hashlib.sha256(b'new lock bytes').hexdigest())))
        manifest.write_bytes(attempted)
        self.assertIn('lyra lock', self.cli('lock', app, '--locked', good=False).stderr)
        self.cli('lock', app)
        self.assertEqual((manifest.read_bytes(), lock.read_bytes()), (old_manifest, old_lock))
        self.assertFalse(journal.exists())

    def test_dependency_queries_show_locked_graph_without_downloading(self):
        self.publish('acme/core', '1.0.0')
        self.publish('acme/tool', '1.0.0', {'implementation': self.dep('acme/core', '^1.0.0', 'self')})
        server, base = self.serve()
        deps = {alias: self.dep('acme/tool', '^1.0.0', base) for alias in ('tool', 'alternate')}
        local = self.pkg('local', 'acme/local', '0.1.0')
        deps['local'] = {'name': 'acme/local', 'version': '^0.1.0', 'path': '../local'}
        app = self.pkg('app', 'acme/app', deps=deps)
        self.cli('lock', app)
        manifest, lockfile = app / 'lyra.json', app / 'lyra.lock'
        before = manifest.read_bytes(), lockfile.read_bytes()
        requests = server.requests[:]
        tree = json.loads(self.cli('tree', '--json', cwd=app).stdout)
        nodes = {node['name']: node for node in tree['packages']}
        self.assertEqual([edge['alias'] for edge in nodes['acme/app']['dependencies'] if edge['name'] == 'acme/tool'], ['alternate', 'tool'])
        self.assertIsNone(nodes['acme/tool']['dependencies'][0]['alias'])
        self.assertEqual(nodes['acme/tool']['dependencies'][0]['range'], '^1.0.0')
        reason = json.loads(self.cli('why', 'acme/core', '--json', cwd=app).stdout)
        self.assertEqual([[step['alias'] for step in chain['steps']] for chain in reason['chains']],
                         [['alternate', None], ['tool', None]])
        self.assertEqual(self.cli('why', 'acme/unknown', cwd=app, good=False).returncode, 1)
        self.assertEqual(server.requests, requests)
        self.assertFalse((self.cache / 'artifacts').exists())
        self.cli('fetch', app, '--locked')
        reason = json.loads(self.cli('why', 'acme/core', '--json', cwd=app).stdout)
        self.assertEqual([chain['steps'][-1]['alias'] for chain in reason['chains']], ['implementation', 'implementation'])
        self.publish('acme/tool', '1.1.0', {'core': self.dep('acme/core', '^1.0.0', 'self')})
        self.publish('acme/tool', '2.0.0')
        self.publish('acme/core', '1.1.0')
        self.pkg('local', 'acme/local', '0.2.0')
        result = self.cli('outdated', '--json', '--all', '--exit-code', cwd=app, good=False)
        self.assertEqual(result.returncode, 1)
        rows = {row['name']: row for row in json.loads(result.stdout)['packages']}
        self.assertEqual((rows['acme/tool']['current'], rows['acme/tool']['wanted'], rows['acme/tool']['latest']),
                         ('1.0.0', '1.1.0', '2.0.0'))
        self.assertEqual(rows['acme/core']['wanted'], '1.1.0')
        self.assertEqual(rows['acme/local']['status'], 'incompatible')
        self.assertIn('lyra add --path', rows['acme/local']['hint'])
        requests = server.requests[:]
        result = self.cli('outdated', '--offline', '--json', '--diagnostics=json', cwd=app)
        self.assertEqual({row['name'] for row in json.loads(result.stdout)['packages']}, {'acme/local', 'acme/tool'})
        self.assertEqual(json.loads(result.stderr)[0]['severity'], 'warning')
        self.assertEqual(server.requests, requests)
        self.assertEqual((manifest.read_bytes(), lockfile.read_bytes()), before)

    def test_targeted_update_moves_shared_transitive_dependencies_and_keeps_other_direct_pins(self):
        self.publish('acme/core', '1.0.0')
        self.publish('acme/tool', '1.0.0', {'core': self.dep('acme/core', '1.0.0', 'self')})
        self.publish('acme/other', '1.0.0', {'core': self.dep('acme/core', '^1.0.0', 'self')})
        app = self.pkg('app', 'acme/app', deps={'tool': self.dep('acme/tool', '^1.0.0'),
                                                'alpha': self.dep('acme/other', '^1.0.0')})
        self.cli('lock', app)
        before = (app / 'lyra.json').read_bytes()
        self.publish('acme/core', '1.1.0')
        self.publish('acme/tool', '1.1.0', {'core': self.dep('acme/core', '1.1.0', 'self')})
        self.publish('acme/other', '1.1.0')
        self.cli('update', 'tool', '--no-fetch', cwd=app)
        self.assertEqual([self.locked(app, name)['version'] for name in ('acme/tool', 'acme/core', 'acme/other')],
                         ['1.1.0', '1.1.0', '1.0.0'])
        self.assertEqual((app / 'lyra.json').read_bytes(), before)
        self.cli('update', '--no-fetch', cwd=app)
        self.assertEqual(self.locked(app, 'acme/other')['version'], '1.1.0')

    def test_verify_reports_corrupt_sources_and_prune_preserves_recent_entries(self):
        self.publish('acme/notes', '1.0.0')
        server, base = self.serve()
        app = self.pkg('app', 'acme/app', deps={'notes': self.dep('acme/notes', '1.0.0', base)})
        self.cli('fetch', app)
        digest = self.locked(app, 'acme/notes')['sha256']
        artifact = self.cache / 'artifacts' / f'{digest}.lypkg'
        expanded = self.cache / 'sources' / digest
        cached_source = expanded / 'src/main.ly'
        self.assertEqual(Path(json.loads(self.cli('cache', 'path', '--json').stdout)['path']), self.cache)
        self.assertEqual(json.loads(self.cli('cache', 'verify', '--json').stdout), {'checked': 1, 'invalid': []})
        cached_source.chmod(cached_source.stat().st_mode | stat.S_IWUSR)
        cached_source.write_bytes(b'tampered source')
        verify = self.cli('cache', 'verify', '--json', '--diagnostics=json', good=False)
        self.assertEqual(json.loads(verify.stdout)['invalid'][0]['sha256'], digest)
        self.assertEqual(json.loads(verify.stderr)[0]['code'], 'LYK0011')
        self.assertEqual(cached_source.read_bytes(), b'tampered source')
        requests = server.requests.count(f'/artifacts/{digest}.lypkg')
        self.cli('fetch', app)
        self.assertEqual(server.requests.count(f'/artifacts/{digest}.lypkg'), requests)
        self.cli('cache', 'verify')
        result = self.cli('cache', 'prune', '--older-than', '1s', '--max-size', '0', '--json')
        self.assertEqual(json.loads(result.stdout)['removed'], [])
        old = time.time() - 72 * 3600
        os.utime(self.cache / 'locks' / f'{digest}.write', (old, old))
        result = self.cli('cache', 'prune', '--older-than', '2d', '--json')
        self.assertGreater(json.loads(result.stdout)['freedBytes'], 0)
        self.assertFalse(artifact.exists())
        self.assertFalse(expanded.exists())
        offline = self.cli('check', app, '--locked', '--offline', good=False)
        self.assertIn('LYK0009', offline.stderr)
        self.assertIn(digest, offline.stderr)
        self.cli('fetch', app, '--locked')
        self.cli('check', app, '--locked', '--offline')

    @unittest.skipUnless(os.name == 'nt', 'requires Windows path semantics')
    def test_dependency_cache_works_beyond_windows_max_path(self):
        self.publish('acme/notes', '1.0.0')
        _, base = self.serve()
        app = self.pkg('app', 'acme/app', deps={'notes': self.dep('acme/notes', '1.0.0', base)})
        cache = self.root / ('a' * 54) / ('b' * 54) / ('c' * 54)
        env = {**self.env, 'LYRA_CACHE': str(cache)}
        self.cli('fetch', app, env=env)
        self.cli('check', app, '--locked', '--offline', env=env)
        digest = self.locked(app, 'acme/notes')['sha256']
        source = cache / 'sources' / digest / 'src/main.ly'
        self.assertGreater(len(str(source)), 260)
        self.assertTrue(source.is_file())

    @unittest.skipUnless(os.name == 'nt', 'requires Windows path semantics')
    def test_archive_rejects_case_colliding_files_on_windows(self):
        import struct

        self.publish('acme/notes', '1.0.0')
        manifest = b'{"name":"acme/notes","version":"1.0.0"}'
        contents = b'LYRA-PACK-1\n' + b''.join(
            struct.pack('>II', len(path), len(data)) + path + data
            for path, data in ((b'lyra.json', manifest), (b'src/Main.ly', b'fn first(): Unit {}'),
                               (b'src/main.ly', b'fn second(): Unit {}')))
        digest = hashlib.sha256(contents).hexdigest()
        (self.registry / 'artifacts' / f'{digest}.lypkg').write_bytes(contents)
        summary = self.registry / 'packages/acme/notes.json'
        document = json.loads(summary.read_bytes())
        document['versions'][0]['sha256'] = digest
        summary.write_text(json.dumps(document))
        version = self.registry / 'packages/acme/notes/1.0.0.json'
        document = json.loads(version.read_bytes())
        document['sha256'] = digest
        version.write_text(json.dumps(document))
        app = self.pkg('app', 'acme/app', deps={'notes': self.dep('acme/notes', '1.0.0')})
        self.assertIn('Windows', self.cli('fetch', app, good=False).stderr)
        self.assertFalse((self.cache / 'sources' / digest).exists())

    def test_compatible_pin_update_and_explicit_prerelease(self):
        self.publish('acme/text', '0.2.3')
        app = self.pkg('app', 'acme/app', deps={'text': self.dep('acme/text', '^0.2.3')})
        self.cli('fetch', app)
        for ver in ('0.2.5', '0.3.0', '0.2.9-rc.1'):
            self.publish('acme/text', ver)
        self.cli('lock', app)
        self.assertEqual(self.locked(app, 'acme/text')['version'], '0.2.3')
        self.cli('lock', app, '--update')
        self.assertEqual(self.locked(app, 'acme/text')['version'], '0.2.5')
        self.pkg('app', 'acme/app', deps={'text': self.dep('acme/text', '0.2.9-rc.1')})
        self.cli('lock', app)
        self.assertEqual(self.locked(app, 'acme/text')['version'], '0.2.9-rc.1')

    def test_backtracking_and_conflict_show_both_paths(self):
        self.publish('acme/text', '1.0.0')
        self.publish('acme/text', '2.0.0')
        self.publish('acme/reader', '1.0.0', {'text': self.dep('acme/text', '1.0.0', 'self')})
        self.publish('acme/reader', '1.1.0', {'alt': self.dep('acme/text', '2.0.0', 'self')})
        self.publish('acme/writer', '1.0.0', {'another': self.dep('acme/text', '1.0.0', 'self')})
        deps = {'reader': self.dep('acme/reader', '^1.0.0'), 'writer': self.dep('acme/writer', '1.0.0')}
        app = self.pkg('app', 'acme/app', deps=deps)
        self.cli('lock', app)
        self.assertEqual(self.locked(app, 'acme/reader')['version'], '1.0.0')
        self.assertEqual(len(json.loads((app / 'lyra.lock').read_text())['packages']), 4)
        deps['reader']['version'] = '1.1.0'
        self.pkg('app', 'acme/app', deps=deps)
        previous = (app / 'lyra.lock').read_bytes()
        error = self.cli('lock', app, good=False).stderr
        for text in ('LYK0002', 'acme/writer', 'acme/reader', 'acme/text 1.0.0', 'acme/text 2.0.0'):
            self.assertIn(text, error)
        self.assertEqual((app / 'lyra.lock').read_bytes(), previous)
        errors = json.loads(self.cli('lock', app, '--diagnostics=json', good=False).stderr)
        self.assertEqual(errors[0]['code'], 'LYK0002')
        chain = errors[0]['chain']
        self.assertEqual({edge['range'] for edge in chain if edge['name'] == 'acme/text'}, {'1.0.0', '2.0.0'})
        self.assertIn('suggestion', errors[0])

    def test_mirror_is_a_distinct_source_even_for_identical_bytes(self):
        self.publish('acme/notes', '1.0.0')
        first, origin = self.serve()
        second, mirror = self.serve()
        app = self.pkg('app', 'acme/consumer', deps={
            'origin': self.dep('acme/notes', '1.0.0', origin),
            'mirror': self.dep('acme/notes', '1.0.0', mirror),
        })
        self.cli('lock', app)
        entries = json.loads((app / 'lyra.lock').read_bytes())['packages']
        packages = [entry for entry in entries if entry['name'] == 'acme/notes']
        self.assertEqual({entry['source'] for entry in packages}, {origin, mirror})
        self.assertEqual(len({entry['id'] for entry in packages}), 2)
        self.assertEqual(len({entry['sha256'] for entry in packages}), 1)
        self.cli('fetch', app, '--locked')
        artifact = '/artifacts/' + packages[0]['sha256'] + '.lypkg'
        self.assertEqual(first.requests.count(artifact) + second.requests.count(artifact), 1)
        other = self.pkg('other', 'acme/other', deps={'notes': self.dep('acme/notes', '1.0.0', mirror)})
        self.cli('fetch', other)
        self.assertEqual(first.requests.count(artifact) + second.requests.count(artifact), 1)
        self.assertEqual(list((self.cache / 'artifacts').glob('*.lypkg')), [self.cache / artifact.lstrip('/')])

    def test_concurrent_fetch_publishes_one_complete_cache_entry(self):
        self.publish('acme/notes', '1.0.0')
        server, base = self.serve()
        dep = self.dep('acme/notes', '1.0.0', base)
        projects = [self.pkg(name, f'acme/{name}', deps={'notes': dep}) for name in ('first', 'second')]
        digest = json.loads((self.registry / 'packages/acme/notes.json').read_bytes())['versions'][0]['sha256']
        with ThreadPoolExecutor(max_workers=2) as pool:
            list(pool.map(lambda project: self.cli('fetch', project), projects))
        self.assertEqual(server.requests.count(f'/artifacts/{digest}.lypkg'), 1)
        self.assertTrue((self.cache / 'sources' / digest / '.lyra/verified').is_file())
        for project in projects:
            self.cli('check', project, '--locked', '--offline')

    def test_retry_after_http_date_and_rate_limit_diagnostic(self):
        class RateLimited(RegistryHandler):
            def do_GET(self):
                if self.path == '/packages/acme/notes.json':
                    self.server.retries += 1
                    if self.server.retries == 1 or self.server.deny:
                        self.send_response(429)
                        self.send_header('Retry-After', formatdate(time.time() + 1, usegmt=True) if not self.server.deny else '0')
                        self.end_headers()
                        return
                super().do_GET()

        self.publish('acme/notes', '1.0.0')
        server, base = self.serve(RateLimited)
        server.retries, server.deny = 0, False
        app = self.pkg('app', 'acme/app', deps={'notes': self.dep('acme/notes', '1.0.0', base)})
        self.cli('lock', app)
        self.assertEqual(server.retries, 2)
        server.deny = True
        result = self.cli('lock', app, '--diagnostics=json', good=False)
        error = json.loads(result.stderr)[0]
        self.assertEqual((error['code'], error['detail']), ('LYK0014', {'code': 'rate_limited', 'status': 429}))
        self.assertEqual(server.retries, 5)

    def test_yank_keep_existing_lock_verify_hash_and_skip_new_resolve(self):
        self.publish('acme/serve', '1.0.0')
        self.publish('acme/serve', '1.1.0')
        deps = {'server': self.dep('acme/serve', '^1.0.0')}
        app = self.pkg('app', 'acme/app', deps=deps)
        self.cli('lock', app)
        chosen = self.locked(app, 'acme/serve')
        self.assertEqual(chosen['version'], '1.1.0')
        index = self.registry / 'packages/acme/serve.json'
        data = json.loads(index.read_text())
        current = data['versions'][1]
        current.update(status='yanked', yankedAt=current['publishedAt'])
        index.write_text(json.dumps(data))
        result = self.cli('fetch', app, '--locked')
        self.assertIn('acme/serve@1.1.0', result.stdout + result.stderr)
        new_app = self.pkg('new-solve', 'acme/fresh', deps=deps)
        self.cli('lock', new_app)
        self.assertEqual(self.locked(new_app, 'acme/serve')['version'], '1.0.0')
        artifact = self.cache / 'artifacts' / (chosen['sha256'] + '.lypkg')
        artifact.write_bytes(b'tampered')
        self.assertIn('LYK0011', self.cli('check', app, '--locked', good=False).stderr)
        self.cli('fetch', app, '--locked')
        self.assertEqual(hashlib.sha256(artifact.read_bytes()).hexdigest(), chosen['sha256'])
        current['sha256'] = '0' * 64
        index.write_text(json.dumps(data))
        self.assertIn('LYK0003', self.cli('fetch', app, '--locked', good=False).stderr)
        current.update(sha256=chosen['sha256'], status='banned', bannedAt=current['publishedAt'], banReason='fixture ban')
        index.write_text(json.dumps(data))
        self.assertIn('fixture ban', self.cli('fetch', app, '--locked', '--offline', good=False).stderr)

    def test_http_fetch_locked_offline_and_no_hidden_scripts(self):
        marker = self.root / 'should-not-exist'
        library = self.pkg('library', 'acme/read', scripts={'prepare': {'command': f'touch {marker}', 'outputs': ['out/ready']}})
        self.cli('pack', library, '--registry', self.registry)
        httpd, base = self.serve()
        app = self.pkg('app', 'acme/client', deps={'read': self.dep('acme/read', '^1.0.0', base)})
        forbidden = {**self.env, 'PATH': ''}
        self.cli('lock', app, env=forbidden)
        pin = self.locked(app, 'acme/read')
        self.assertEqual(pin['source'], base)
        discovery = '/.well-known/lyra-registry.json'
        summary = '/packages/acme/read.json'
        version = '/packages/acme/read/1.0.0.json'
        artifact = '/artifacts/' + pin['sha256'] + '.lypkg'
        self.assertEqual(httpd.requests, [discovery, summary, version])
        previous = (app / 'lyra.lock').read_bytes()
        missing = self.cli('fetch', app, '--offline', '--locked', good=False, env=forbidden)
        self.assertIn('acme/read@1.0.0', missing.stderr)
        self.assertIn(pin['sha256'], missing.stderr)
        self.assertEqual(httpd.requests, [discovery, summary, version])
        warnings = self.cli('fetch', app, '--locked', env=forbidden)
        self.assertIn('prepare', warnings.stdout + warnings.stderr)
        self.assertEqual(httpd.requests[3:], [discovery, summary, artifact])
        self.assertGreaterEqual(httpd.revalidated, 1)
        self.cli('fetch', app, '--offline', '--locked', env=forbidden)
        self.assertEqual(len(httpd.requests), 6)
        self.assertEqual((app / 'lyra.lock').read_bytes(), previous)
        self.cli('lock', app, '--update', env=forbidden)
        self.assertEqual(httpd.requests[6:], [discovery, summary])
        self.assertFalse(marker.exists())
        self.assertIn('read_only', self.cli('search', '--registry', base, good=False).stderr)

        summary_path = self.registry / summary.lstrip('/')
        body = json.loads(summary_path.read_bytes())
        record = body['versions'][0]
        record.update(status='banned', bannedAt=record['publishedAt'], banReason='cached release is now banned')
        summary_path.write_text(json.dumps(body))
        self.cli('fetch', app, '--offline', '--locked', env=forbidden)
        self.assertIn(record['banReason'], self.cli('fetch', app, '--locked', good=False, env=forbidden).stderr)
        self.assertIn(record['banReason'], self.cli('fetch', app, '--offline', '--locked', good=False, env=forbidden).stderr)

    def test_user_default_registry_and_explicit_override(self):
        self.publish('acme/notes', '1.0.0')
        server, base = self.serve(ApiRegistryHandler)
        self.assertIn('lyra config set registry', self.cli('search', good=False).stderr)
        self.cli('config', 'set', 'registry', 'HTTPS://registry.invalid:443///')
        self.assertEqual(self.cli('config', 'get', 'registry').stdout.strip(), 'https://registry.invalid')
        self.cli('search', 'explicit', '--registry', base)

        self.cli('config', 'set', 'registry', base + '/')
        self.cli('config', 'set', 'registry', base + '?invalid', good=False)
        self.assertEqual(self.cli('config', 'get', 'registry').stdout.strip(), base)
        self.cli('search', 'default')

        self.cli('config', 'unset', 'registry')
        self.cli('config', 'get', 'registry', good=False)
        self.cli('search', 'after-unset', '--registry', base)
        self.assertEqual([query['q'] for query in server.queries], [['explicit'], ['default'], ['after-unset']])

    def test_api_publish_retry_governance_and_search(self):
        library = self.publish('acme/notes', '1.0.0')
        server, base = self.serve(ApiRegistryHandler)
        self.addCleanup(lambda: self.cli('logout', base))
        token = ApiRegistryHandler.write_token
        self.cli('config', 'set', 'registry', base + '/')
        login = self.cli('login', stdin=token + '\n')
        self.assertIn('(acme)', login.stdout)
        self.assertNotIn(token, login.stdout + login.stderr)
        metadata = library / 'display.json'
        metadata.write_text('{"description":"notes","license":"MIT"}')
        readme = library / 'README.md'
        readme.write_bytes(b'# Notes\n')
        publish = ('publish', library, '--metadata', metadata, '--readme', readme)
        self.cli(*publish)
        self.cli(*publish)
        self.assertEqual(len(server.uploads), 3)
        self.assertEqual(server.uploads[0], server.uploads[1])
        self.assertEqual(server.uploads[1], server.uploads[2])
        self.assertEqual(json.loads(server.uploads[0]['metadata']), json.loads(metadata.read_bytes()))
        self.assertEqual(server.uploads[0]['readme'], readme.read_bytes())
        (library / 'src/main.ly').write_text('fn main(): Unit { print(0) }')
        self.assertIn('version_exists', self.cli(*publish, good=False).stderr)

        self.cli('registry', 'yank', 'acme/notes@1.0.0')
        self.cli('registry', 'unyank', 'acme/notes@1.0.0', '--registry', base)
        self.cli('registry', 'ban', 'acme/notes', '--reason', 'fixture')
        self.cli('registry', 'unban', 'acme/notes')
        self.assertEqual(server.actions, [('/v1/packages/acme/notes/versions/1.0.0/yank', None),
                                          ('/v1/packages/acme/notes/versions/1.0.0/unyank', None),
                                          ('/v1/packages/acme/notes/ban', {'reason': 'fixture'}),
                                          ('/v1/packages/acme/notes/unban', None)])

        search = json.loads(self.cli('search', 'notes', '--limit', '1').stdout)
        self.assertEqual(search['items'][0]['name'], 'acme/notes')
        self.assertNotIn('license', search['items'][0])
        self.assertIsNone(search['nextCursor'])
        self.assertEqual(server.queries[-1], {'q': ['notes'], 'limit': ['1'], 'sort': ['relevance']})
        self.cli('logout')
        yank = ('registry', 'yank', 'acme/notes@1.0.0')
        self.assertIn('authentication_required', self.cli(*yank, good=False).stderr)

    def test_search_filters_sort_and_cursor_binding(self):
        text = 'note & 文'
        display = dict(description=text, keywords=['C++'], license='MIT')
        self.search_release('acme/alpha', '1.9.0')
        self.search_release('acme/alpha', '1.10.0', description=text, keywords=['Straße'],
                            license='MIT OR Apache-2.0', homepage='https://fixture.invalid/alpha')
        self.search_release('acme/alpha', '2.0.0', status='yanked')
        self.search_release('acme/alpha', '3.0.0', status='banned')
        self.search_release('beta/bravo', updated='2026-11-30T13:00:00Z', **display)
        self.search_release('acme/other-keyword', **{**display, 'keywords': ['C++ tools']})
        self.search_release('acme/other-license', **{**display, 'license': 'MIT AND Apache-2.0'})
        self.search_release('acmetools/other-publisher', **display)
        self.search_release('acme/other-text', **{**display, 'description': 'unrelated'})
        self.search_release('acme/retired', status='yanked', **display)
        self.search_release('acme/retired', '2.0.0', status='banned', **display)

        filters = dict(keyword=['STRASSE', 'C++'], license=['MIT OR Apache-2.0', 'MIT'], publisher=['acme', 'beta'])
        server, base = self.serve(ApiRegistryHandler, search=dict(filters=list(filters), sorts=['relevance', 'recent', 'name']))

        def search(*, query=text, limit='1', sort='name', cursor=None, good=True, **overrides):
            args = ['search', query, '--registry', base, '--limit', limit, '--sort', sort]
            for name, values in {**filters, **overrides}.items():
                for value in values:
                    args.extend([f'--{name}', value])
            if cursor is not None:
                args.extend(['--cursor', cursor])
            return self.cli(*args, good=good)

        first = json.loads(search().stdout)
        self.assertEqual([item['name'] for item in first['items']], ['acme/alpha'])
        self.assertEqual(first['items'][0]['latest'], {'version': '1.10.0', 'status': 'active'})
        self.assertEqual(first['items'][0]['license'], 'MIT OR Apache-2.0')
        self.assertEqual(first['items'][0]['homepage'], 'https://fixture.invalid/alpha')
        self.assertEqual(server.queries[0], {'q': [text], 'limit': ['1'], 'sort': ['name'], **filters})
        cursor = first['nextCursor']
        self.assertIsInstance(cursor, str)
        second = json.loads(search(cursor=cursor, keyword=['c++', 'Straße', 'C++'],
                                   license=['MIT', 'MIT OR Apache-2.0'], publisher=['beta', 'acme']).stdout)
        self.assertEqual([item['name'] for item in second['items']], ['beta/bravo'])
        self.assertEqual(second['items'][0]['license'], 'MIT')
        self.assertIsNone(second['nextCursor'])
        self.assertEqual(server.queries[1]['cursor'], [cursor])

        changes = (dict(keyword=['C++']), dict(license=['MIT']), dict(publisher=['acme']),
                   dict(sort='recent'), dict(query='note'), dict(limit='2'))
        for change in changes:
            with self.subTest(change=change):
                error = search(cursor=cursor, good=False, **change).stderr
                self.assertIn('invalid_cursor', error)
                self.assertIn('HTTP 400', error)
        self.assertIn('invalid_cursor', search(cursor='unknown+/=', good=False).stderr)
        self.assertEqual(json.loads(search(license=['mit']).stdout)['items'], [])

        browse = ('search', '--registry', base, '--limit', '1')
        named = json.loads(self.cli(*browse, '--sort', 'name', '--sort', 'name').stdout)
        self.assertEqual(named['items'][0]['name'], 'acme/alpha')
        self.assertEqual(server.queries[-1]['sort'], ['name'])
        recent = json.loads(self.cli(*browse).stdout)
        self.assertEqual(recent['items'][0]['name'], 'beta/bravo')
        self.assertEqual(server.queries[-1]['sort'], ['recent'])

    def test_search_checks_discovery_before_using_new_options(self):
        self.search_release('acme/notes', keywords=['Notes'])
        server, base = self.serve(ApiRegistryHandler)
        search = ('search', 'notes', '--registry', base)
        self.cli(*search, '--sort', 'recent')
        for flag, value in (('--keyword', 'notes'), ('--license', 'MIT'), ('--publisher', 'acme'), ('--sort', 'name')):
            with self.subTest(flag=flag):
                error = self.cli(*search, flag, value, good=False).stderr
                self.assertIn('read_only', error)
                self.assertIn(flag, error)
        for args in (('--topic', 'notes'), ('--sort', 'popular'), ('--sort', 'name', '--sort', 'recent')):
            with self.subTest(args=args):
                self.assertIn('LYK0001', self.cli(*search, *args, good=False).stderr)
        self.assertEqual(len(server.queries), 1)

        discovery = self.registry / '.well-known/lyra-registry.json'
        original = json.loads(discovery.read_bytes())
        supported = dict(filters=['keyword'], sorts=['name'], futureField=True)
        discovery.write_text(json.dumps({**original, 'search': supported}))
        result = json.loads(self.cli(*search, '--keyword', 'NOTES', '--sort', 'name').stdout)
        self.assertEqual(result['items'][0]['name'], 'acme/notes')
        self.cli(*search, '--sort', 'relevance')
        self.assertIn('read_only', self.cli(*search, '--license', 'MIT', good=False).stderr)

        invalid_options = (None, dict(filters=['keyword']), dict(filters='keyword', sorts=['name']),
                           dict(filters=['topic'], sorts=['name']), dict(filters=['keyword'], sorts=['popular']),
                           dict(filters=['keyword', 'keyword'], sorts=['name']))
        for options in invalid_options:
            with self.subTest(options=options):
                discovery.write_text(json.dumps({**original, 'search': options}))
                self.assertIn('registry_invalid', self.cli(*search, good=False).stderr)
        discovery.write_text(json.dumps({**original, 'capabilities': ['publish'], 'search': supported}))
        self.assertIn('registry_invalid', self.cli(*search, good=False).stderr)
        self.assertEqual(len(server.queries), 3)

    def test_search_rejects_invalid_license_metadata(self):
        self.search_release('acme/notes', license=123)
        _, base = self.serve(ApiRegistryHandler)
        error = self.cli('search', '--registry', base, good=False).stderr
        self.assertIn('invalid_metadata', error)
        self.assertIn('license', error)

    def test_restricted_caches_are_bound_to_source_and_credential(self):
        self.publish('acme/notes', '1.0.0')
        _, base = self.serve(ApiRegistryHandler, restricted=True)
        app = self.pkg('app', 'acme/consumer', deps={'notes': self.dep('acme/notes', '1.0.0', base)})
        required_login = self.cli('lock', app, good=False).stderr
        self.assertIn('LYK0010', required_login)
        self.assertIn('lyra login', required_login)
        with_token = {**self.env, 'LYRA_REGISTRY_SOURCE': base + '/', 'LYRA_REGISTRY_TOKEN': 'fixture-reader-a'}
        self.cli('lock', app, env=with_token)
        self.cli('fetch', app, '--locked', env=with_token)
        self.cli('fetch', app, '--locked', '--offline', env=with_token)
        self.assertFalse((self.cache / 'artifacts').exists())
        self.assertEqual(len(list(self.cache.glob('restricted/*/artifacts/*.lypkg'))), 1)
        for file in self.cache.rglob('*'):
            if file.is_file():
                self.assertNotIn(b'fixture-reader-a', file.read_bytes())
        other_token = {**with_token, 'LYRA_REGISTRY_TOKEN': 'fixture-reader-b'}
        self.assertIn('LYK0009', self.cli('fetch', app, '--locked', '--offline', env=other_token, good=False).stderr)
        denied = {**with_token, 'LYRA_REGISTRY_TOKEN': 'fixture-no-read'}
        self.assertIn('LYK0010', self.cli('lock', app, env=denied, good=False).stderr)
        other_source = {**with_token, 'LYRA_REGISTRY_SOURCE': base + '/another'}
        self.assertIn('LYK0010', self.cli('lock', app, env=other_source, good=False).stderr)

    def test_discovery_and_version_document_validation(self):
        self.publish('acme/notes', '1.0.0')
        app = self.pkg('app', 'acme/consumer', deps={'notes': self.dep('acme/notes', '1.0.0')})
        discovery = self.registry / '.well-known/lyra-registry.json'
        original = json.loads(discovery.read_bytes())
        discovery.write_text(json.dumps({**original, 'protocol': 2}))
        self.assertIn('LYK0015', self.cli('lock', app, good=False).stderr)
        discovery.unlink()
        self.assertIn('LYK0015', self.cli('lock', app, good=False).stderr)
        discovery.write_text(json.dumps(original))
        version = self.registry / 'packages/acme/notes/1.0.0.json'
        document = json.loads(version.read_bytes())
        version.write_text(json.dumps({**document, 'sha256': 'f' * 64}))
        self.assertIn('LYK0005', self.cli('lock', app, good=False).stderr)
        version.write_text(json.dumps({**document, 'kind': 'lib'}))
        self.cli('lock', app)
        previous = (app / 'lyra.lock').read_bytes()
        self.assertIn('LYK0005', self.cli('fetch', app, '--locked', good=False).stderr)
        self.assertEqual((app / 'lyra.lock').read_bytes(), previous)

    @unittest.skipUnless(OPENSSL, 'OpenSSL is needed to create a signature fixture')
    def test_readme_and_required_publisher_signature(self):
        self.publish('acme/notes', '1.0.0')
        discovery = self.registry / '.well-known/lyra-registry.json'
        discovery.write_text(json.dumps({**json.loads(discovery.read_bytes()), 'trust': {'publisherSignatures': 'required'}}))
        app = self.pkg('app', 'acme/consumer', deps={'notes': self.dep('acme/notes', '1.0.0')})
        self.assertIn('LYK0005', self.cli('lock', app, good=False).stderr)
        version = self.registry / 'packages/acme/notes/1.0.0.json'
        document = json.loads(version.read_bytes())
        readme = version.with_suffix('') / 'readme.md'
        readme.parent.mkdir()
        readme.write_bytes(b'# Notes\n')
        document['readme'] = dict(path='readme.md', bytes=len(readme.read_bytes()), sha256=hashlib.sha256(readme.read_bytes()).hexdigest())
        identity = self.root / 'release.txt'
        identity.write_bytes(('lyra-release-v1\nacme/notes\n1.0.0\n' + document['sha256'] + '\n').encode('ascii'))
        key = self.root / 'fixture.pem'

        def openssl(*args):
            return subprocess.run([OPENSSL, *args], check=True, capture_output=True, timeout=15).stdout

        openssl('genpkey', '-algorithm', 'ED25519', '-out', key)
        public = openssl('pkey', '-in', key, '-pubout', '-outform', 'DER')[-32:]
        sig = openssl('pkeyutl', '-sign', '-rawin', '-inkey', key, '-in', identity)

        def encode(value):
            return base64.urlsafe_b64encode(value).decode('ascii').rstrip('=')

        signature = dict(algorithm='ed25519', publicKey=encode(public), keyid=encode(hashlib.sha256(public).digest()), sig=encode(sig))
        document['signatures'] = [signature]
        version.write_text(json.dumps(document))
        self.cli('lock', app)
        self.assertIn('签名已验证', self.cli('fetch', app, '--locked').stdout)
        readme.write_bytes(b'# Modified\n')
        self.assertIn('LYK0005', self.cli('fetch', app, '--locked', good=False).stderr)
        signature['sig'] = encode(bytes(64))
        version.write_text(json.dumps(document))
        self.assertIn('LYK0005', self.cli('lock', app, '--locked', good=False).stderr)

    def test_invalid_manifest_or_incomplete_archive_is_rejected(self):
        app = self.pkg('app', 'acme/client', deps={'invalid': self.dep('acme//notes', '^1.0.0')})
        self.assertIn('LYK0001', self.cli('lock', app, good=False).stderr)
        self.assertFalse((app / 'lyra.lock').exists())
        name = b'src/notes.ly'
        contents = b'LYRA-PACK-1\n' + len(name).to_bytes(4, 'big') + (1).to_bytes(4, 'big') + name + b'X'
        digest = hashlib.sha256(contents).hexdigest()
        self.publish('acme/lib', '1.0.0')
        summary = self.registry / 'packages/acme/lib.json'
        document = self.registry / 'packages/acme/lib/1.0.0.json'
        old = json.loads(summary.read_bytes())
        old['versions'][0]['sha256'] = digest
        summary.write_text(json.dumps(old))
        document.write_text(json.dumps({**json.loads(document.read_bytes()), 'sha256': digest}))
        (self.registry / 'artifacts' / (digest + '.lypkg')).write_bytes(contents)
        self.pkg('app', 'acme/client', deps={'safe': self.dep('acme/lib', '1.0.0')})
        self.assertIn('LYK0001', self.cli('fetch', app, good=False).stderr)
        self.assertFalse((app / 'lyra.lock').exists())
        self.assertFalse(list(self.cache.glob('sources/*')))


if __name__ == '__main__':
    unittest.main()
