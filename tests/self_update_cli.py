import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
import zipfile


ROOT = Path(__file__).resolve().parents[1]
WINDOWS = os.name == 'nt'
BINARY = 'lyra.exe' if WINDOWS else 'lyra'
INSTALLER = 'install.ps1' if WINDOWS else 'install.sh'
PLATFORM = 'windows-x64' if WINDOWS else f'ubuntu22.04-{platform.machine()}'
EXTENSION = '.zip' if WINDOWS else '.tar.gz'
MANIFEST = Path('share/lyra/sdk-sha256.txt')

WINDOWS_FIXTURE = r'''
param([int] $ReleasePage, [string] $ReleaseOutput, [string] $InstallDir, [string] $Tag,
      [string] $ExpectedVersion, [int] $WaitProcessId, [switch] $NoPath)
$ErrorActionPreference = 'Stop'
if ($ReleasePage) {
    Copy-Item -LiteralPath (Join-Path $env:LYRA_TEST_UPDATE_RELEASES "$ReleasePage.json") -Destination $ReleaseOutput
    exit 0
}
& (Join-Path $PSScriptRoot 'actual-install.ps1') -InstallDir $InstallDir -Tag $Tag `
    -ExpectedVersion $ExpectedVersion -WaitProcessId $WaitProcessId -NoPath:$NoPath `
    -ArchivePath $env:LYRA_TEST_UPDATE_ARCHIVE -Sha256 $env:LYRA_TEST_UPDATE_HASH
exit $LASTEXITCODE
'''

LINUX_FIXTURE = r'''
if [ "$1" = --release-page ]; then
    cp -- "$LYRA_TEST_UPDATE_RELEASES/$2.json" "$4"
    exit $?
fi
exec /bin/sh "$(dirname "$0")/actual-install.sh" "$@" \
    --archive "$LYRA_TEST_UPDATE_ARCHIVE" --sha256 "$LYRA_TEST_UPDATE_HASH"
'''


def sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def manifest(sdk):
    files = sorted(path for path in sdk.rglob('*') if path.is_file())
    (sdk / MANIFEST).parent.mkdir(parents=True, exist_ok=True)
    (sdk / MANIFEST).write_text(''.join(f'{sha256(path)}  {path.relative_to(sdk).as_posix()}\n' for path in files),
                                encoding='utf-8')


def version(binary, environment=None):
    output = subprocess.check_output([binary, '--version'], env=environment, text=True, encoding='utf-8', timeout=10)
    return output.strip().removeprefix('lyra ')


def release(number, *, checksum=True, sdk=True, draft=False):
    assets = []
    if checksum:
        assets.append({'name': 'SHA256SUMS'})
    if sdk:
        assets.append({'name': f'lyra-{number}-{PLATFORM}{EXTENSION}'})
    return {'tag_name': f'v{number}', 'draft': draft, 'prerelease': '-' in number, 'assets': assets}


class SelfUpdate(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix='lyra-update-')
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        self.sdk = self.root / '安装 SDK'
        self.binary = self.sdk / 'bin' / ('lyra.exe' if WINDOWS else 'lyra.real')
        self.binary.parent.mkdir(parents=True)
        shutil.copy2(LYRA, self.binary)
        self.env = dict(os.environ, HOME=str(self.root), LYRA_TEST_UPDATE_RELEASES=str(self.root))
        if WINDOWS:
            for library in LYRA.parent.glob('*.dll'):
                shutil.copy2(library, self.binary.parent)
        else:
            libraries = str(LYRA.parent.parent / 'lib/lyra/host')
            if os.environ.get('LD_LIBRARY_PATH'):
                libraries += ':' + os.environ['LD_LIBRARY_PATH']
            self.env['LD_LIBRARY_PATH'] = libraries
            launcher = self.binary.with_name('lyra')
            shutil.copy2(ROOT / 'cmake/lyra-launcher.sh.in', launcher)
            launcher.chmod(0o755)
            self.binary = launcher
            existing_link = self.root / '.local' / 'bin' / 'lyra'
            existing_link.parent.mkdir(parents=True)
            existing_link.symlink_to(launcher)
        installer = self.sdk / 'libexec' / 'lyra' / INSTALLER
        installer.parent.mkdir(parents=True)
        shutil.copy2(ROOT / INSTALLER, installer.with_name(f'actual-{INSTALLER}'))
        installer.write_text(WINDOWS_FIXTURE if WINDOWS else LINUX_FIXTURE, encoding='ascii', newline='\n')
        manifest(self.sdk)
        self.current = version(self.binary, self.env)
        self.next_major = int(self.current.split('.')[0]) + 1
        self.target = f'{self.next_major}.0.0'

    def page(self, number, releases):
        (self.root / f'{number}.json').write_text(json.dumps(releases), encoding='utf-8')

    def execute(self, *arguments):
        return subprocess.run([self.binary, 'self-update', *arguments], env=self.env, text=True, encoding='utf-8',
                              errors='replace', capture_output=True, timeout=90)

    def prepare_archive(self):
        self.page(1, [release(self.target)])
        payload = self.root / f'lyra-{self.target}-{PLATFORM}'
        (payload / 'bin').mkdir(parents=True)
        shutil.copy2(PAYLOAD, payload / 'bin' / BINARY)
        (payload / 'new-sdk-file').write_text(self.target, encoding='ascii')
        manifest(payload)
        archive = self.root / (payload.name + EXTENSION)
        if WINDOWS:
            with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED) as zipped:
                for file in payload.rglob('*'):
                    if file.is_file():
                        zipped.write(file, file.relative_to(self.root).as_posix())
        else:
            with tarfile.open(archive, 'w:gz') as compressed:
                compressed.add(payload, arcname=payload.name)
        self.env.update(LYRA_TEST_UPDATE_ARCHIVE=str(archive), LYRA_TEST_UPDATE_HASH=sha256(archive),
                        LYRA_TEST_UPDATE_VERSION=self.target)

    def await_windows_result(self, result):
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        logs = list(self.root.glob('.lyra-update-*.log'))
        self.assertEqual(len(logs), 1, result.stdout)
        self.assertIn(logs[0].name, result.stdout)
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            log = logs[0].read_text(encoding='utf-8-sig')
            if 'Installed Lyra' in log or 'SDK update failed.' in log:
                return log
            time.sleep(0.1)
        self.fail(log)

    def test_paginates_and_picks_semver_for_channel(self):
        early = f'{self.next_major + 1}.0.0-rc.2'
        newest = f'{self.next_major + 1}.0.0-rc.10'
        self.page(1, [release(early)] + [release(f'{self.next_major + 2}.0.0', draft=True)] * 99)
        self.page(2, [release(self.target), release(newest), release(f'{self.next_major + 3}.0.0', checksum=False),
                      release(f'{self.next_major + 4}.0.0', sdk=False), release(f'{self.next_major + 1}.0.1-rc.01')])
        result = self.execute('--check')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f'→ {newest if "-" in self.current else self.target}', result.stdout)
        result = self.execute('--prerelease', '--check')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f'→ {newest}', result.stdout)
        self.assertEqual(version(self.binary, self.env), self.current)

    def test_no_update_for_current_or_older_release(self):
        self.page(1, [release(self.current), release('0.0.0-0')])
        result = self.execute()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('已是可用的最新版本', result.stdout)

    def test_checksum_failure_preserves_previous_sdk(self):
        self.prepare_archive()
        self.env['LYRA_TEST_UPDATE_HASH'] = '0' * 64
        result = self.execute()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('SHA-256', result.stderr)
        self.assertEqual(version(self.binary, self.env), self.current)

    def test_upgrades_and_keeps_unmanaged_files_in_backup(self):
        self.prepare_archive()
        (self.sdk / 'old-user-file').write_text('keep', encoding='ascii')
        if not WINDOWS:
            self.binary = self.root / '.local' / 'bin' / 'lyra'
        result = self.execute()
        if WINDOWS:
            self.assertIn(f'Installed Lyra {self.target}', self.await_windows_result(result))
        else:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(self.binary.readlink(), self.sdk / 'bin' / 'lyra')
        self.assertEqual(version(self.binary, self.env), self.target)
        self.assertEqual((self.sdk / 'new-sdk-file').read_text(encoding='ascii'), self.target)
        self.assertFalse((self.sdk / 'old-user-file').exists())
        backups = list(self.root.glob('.lyra-backup-*/old-user-file'))
        self.assertEqual([file.read_text(encoding='ascii') for file in backups], ['keep'])

    def test_version_failure_after_move_rolls_back(self):
        self.prepare_archive()
        self.env['LYRA_TEST_UPDATE_FAIL_AFTER_MOVE'] = '1'
        result = self.execute()
        if WINDOWS:
            self.assertIn('SDK update failed.', self.await_windows_result(result))
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('version check', result.stderr)
        self.assertEqual(version(self.binary, self.env), self.current)
        self.assertFalse((self.sdk / 'new-sdk-file').exists())
        self.assertEqual(list(self.root.glob('.lyra-backup-*')), [])

    @unittest.skipUnless(WINDOWS, 'Windows holds open executable images')
    def test_reports_another_cli_using_the_sdk(self):
        self.prepare_archive()
        with subprocess.Popen([self.binary, 'lsp', '--stdio'], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, env=self.env) as server:
            try:
                log = self.await_windows_result(self.execute())
                self.assertIn('Close the Lyra language server or CLI', log)
                self.assertIn('SDK update failed.', log)
            finally:
                server.stdin.close()
        self.assertEqual(version(self.binary, self.env), self.current)


if __name__ == '__main__':
    LYRA = Path(sys.argv.pop(1)).resolve()
    PAYLOAD = Path(sys.argv.pop(1)).resolve()
    unittest.main()
