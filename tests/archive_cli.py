import io
import os
from pathlib import Path
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile

from platform_cli import assert_linkage, executable, isolated_environment


COMPILER = Path(sys.argv.pop(1)).resolve()
CONTENTS = b'plain\0bytes\xff'
NAME = 'dir/文件.bin'

SOURCE = r'''
import std.archive.{ArchiveEntry, ArchiveError, ArchiveErrorKind, ArchiveExtractOptions, ArchiveFormat, ArchiveKind, ArchiveReader, ArchiveWriter, extractArchive, mountArchive}
import std.fs.{FileKind, FileSystem, ReadDirFileSystem, StatFileSystem, SymlinkKind, listDir, mkdirAll, pathJoin, readFrom, readlink, stat}
import std.io.{ByteBuffer, File, MemoryReader, MutableByteView, ReadResult, SeekOrigin, readBytes, writeBytes}
import std.os.{Platform, platform}
import std.time.{Instant}

fn produce(name: String, format: ArchiveFormat, content: Bytes): Result<Unit, Error> {
    val output = File.openWrite(name)?
    defer output.close()
    val writer = ArchiveWriter.open(output, format, zip64: format == ArchiveFormat.Zip)?
    defer { val _ = writer.close() }
    val modified = Instant.fromUnix(1700000000, 123456700).unwrap()
    writer.addEntry(ArchiveEntry("dir", ArchiveKind.Directory, mode: Some(488), modified: Some(modified)))?
    val item = ArchiveEntry("dir/文件.bin", ArchiveKind.Regular, content.size, Some(416), modified: Some(modified))
    writer.add(item, MemoryReader(content), ByteBuffer(2))?
    if format == ArchiveFormat.Tar {
        writer.addEntry(ArchiveEntry("hard", ArchiveKind.Hardlink(item.path)))?
        writer.addEntry(ArchiveEntry("dir/soft", ArchiveKind.Symlink("../dir/文件.bin", SymlinkKind.File)))?
    }
    writer.finish()?
    output.flush()?
    Ok({})
}

fn extract(input: String, output: String, options: ArchiveExtractOptions = ArchiveExtractOptions()): Result<Unit, Error> {
    val file = File.openRead(input)?
    defer file.close()
    val archive = ArchiveReader.open(file, (stat(file)?).size)?
    defer { val _ = archive.close() }
    val _ = extractArchive(archive, output, options)?
    Ok({})
}

fn mount(input: String): Result<Unit, Error> {
    val file = File.openRead(input)?
    defer file.close()
    val _ = mountArchive(file, (stat(file)?).size)?
    Ok({})
}

fn checkDirectory(listing: dyn ReadDirFileSystem, metadata: dyn StatFileSystem, content: Bytes): Result<Unit, Error> {
    val root = listing.readDir(".")?
    var foundDir = false
    for entry in root {
        if entry.name == b"dir" { foundDir = entry.kind == Some(FileKind.Directory) }
    }
    #assert(foundDir)
    #assert((metadata.stat(".")?).unwrap().kind == FileKind.Directory)
    #assert((metadata.stat("dir")?).unwrap().kind == FileKind.Directory)
    val data = (metadata.stat("dir/文件.bin")?).unwrap()
    #assert(data.kind == FileKind.Regular && data.size == Some(content.size))
    #assert(metadata.stat("dir/absent")? == None && listing.readDir("dir/absent").isErr())
    #assert(listing.readDir("dir/文件.bin").isErr() && listing.readDir("dir/../dir").isErr())
    Ok({})
}

class InterruptedInput(val file: File) {
    var staging: String? = None

    pub fn readAt(offset: Int, destination: MutableByteView): ReadResult {
        val children = match listDir("rollback") {
            Ok(entries) => entries,
            Err(error) => { return ReadResult.Failed(0, Error(error)) },
        }
        if children.size == 0 { return file.readAt(offset, destination) }
        val path = pathJoin("rollback", children[0])
        if let Err(error) = writeBytes(pathJoin(path, "left-behind"), b"fixture") {
            return ReadResult.Failed(0, Error(error))
        }
        staging = Some(path)
        ReadResult.Failed(0, Error("interrupted fixture source"))
    }
}

fn checkCleanup(): Result<Unit, Error> {
    mkdirAll("rollback")?
    val file = File.openRead("interrupted.tar")?
    defer file.close()
    val input = InterruptedInput(file)
    val archive = ArchiveReader.open(input, (stat(file)?).size)?
    defer { val _ = archive.close() }
    match extractArchive(archive, "rollback/result") {
        Ok(_) => { throw Exception("expected an interrupted extraction") },
        Err(error) => {
            #assert(error.kind == ArchiveErrorKind.Restore && error.path == input.staging && error.path != None)
            val primary = error.cause.unwrap()
            #assert((primary.original as? ArchiveError).unwrap().kind == ArchiveErrorKind.Read)
            #assert(primary.suppressed.size == 1)
            val cleanup = (primary.suppressed[0].original as? ArchiveError).unwrap()
            #assert(cleanup.kind == ArchiveErrorKind.Restore && cleanup.path == error.path)
            #assert(readBytes(pathJoin(error.path.unwrap(), "left-behind"))? == b"fixture")
        },
    }
    Ok({})
}

async fn main(): Result<Unit, Error> {
    val content = b"plain\0bytes\xff"
    produce("made.tar", ArchiveFormat.Tar, content)?
    produce("made.zip", ArchiveFormat.Zip, content)?
    val file = File.openRead("fixture.tar")?
    defer file.close()
    #assert(file.seek(1)? == 1)
    val mounted = mountArchive(file, (stat(file)?).size)?
    val directory = mounted as dyn FileSystem
    checkDirectory(mounted as dyn ReadDirFileSystem, mounted as dyn StatFileSystem, content)?
    #assert((mounted.readDir("empty")?).size == 0)
    val item = (mounted.stat("dir/文件.bin")?).unwrap()
    val alias = (mounted.stat("hard")?).unwrap()
    #assert(item.mode == Some(416) && alias.mode == item.mode && alias.size == item.size)
    #assert(item.hardLinkCount == Some(2) && alias.hardLinkCount == item.hardLinkCount)
    #assert(item.modifiedAt == Some(Instant.fromUnix(1700000000, 123456700).unwrap()))
    #assert(readFrom(directory, "dir/文件.bin", 100)? == content)
    #assert(readFrom(directory, "hard", 100)? == content)
    #assert(file.seek(0, SeekOrigin.Current)? == 1)
    #assert(directory.openRead("dir/../hard").isErr())
    val posix = platform() != Platform.Windows
    if posix {
        #assert((mounted.stat("dir/soft")?).unwrap().kind == FileKind.Symlink)
        #assert(mounted.readDir("dir/soft").isErr() && directory.openRead("dir/soft").isErr())
    }
    val zip = File.openRead("fixture.zip")?
    defer zip.close()
    val zipped = mountArchive(zip, (stat(zip)?).size)?
    checkDirectory(zipped as dyn ReadDirFileSystem, zipped as dyn StatFileSystem, content)?
    #assert((zipped.stat("dir")?).unwrap().mode == None)
    extract("fixture.tar", "restored-tar", ArchiveExtractOptions(restoreOwner: posix))?
    extract("fixture.zip", "restored-zip")?
    #assert(readBytes("restored-tar/dir/文件.bin")? == content)
    #assert(readBytes("restored-zip/dir/文件.bin")? == content)
    val info = (stat("restored-tar/dir/文件.bin")?).unwrap()
    #assert(info.hardLinkCount == Some(2))
    #assert(info.identity == (stat("restored-tar/hard")?).unwrap().identity)
    #assert(info.modifiedAt.unixSeconds == 1700000000)
    if posix {
        #assert(info.posix.unwrap().mode == 416)
        #assert(info.modifiedAt.nanosecond == 123456700)
        #assert(readlink("restored-tar/dir/soft")? == "../dir/文件.bin")
    }
    #assert(match extract("fixture.zip", "over-budget", ArchiveExtractOptions(maxBytes: 1)) {
        Err(error) => (error.original as? ArchiveError).unwrap().kind == ArchiveErrorKind.Limit,
        Ok(_) => false,
    })
    #assert(extract("invalid.tar", "invalid").isErr())
    #assert(extract("link-parent.tar", "link-parent").isErr())
    #assert(mount("link-parent.tar").isErr())
    checkCleanup()?
    Ok({})
}
'''


def tar_fixture(path, symlink):
    uid = os.getuid() if hasattr(os, 'getuid') else 0
    gid = os.getgid() if hasattr(os, 'getgid') else 0
    with tarfile.open(path, 'w', format=tarfile.PAX_FORMAT) as archive:
        directory = tarfile.TarInfo('dir/')
        directory.type = tarfile.DIRTYPE
        directory.mode = 0o750
        directory.uid, directory.gid = uid, gid
        archive.addfile(directory)
        empty = tarfile.TarInfo('empty/')
        empty.type = tarfile.DIRTYPE
        empty.mode = 0o755
        empty.uid, empty.gid = uid, gid
        archive.addfile(empty)
        data = tarfile.TarInfo('./' + NAME)
        data.mode = 0o640
        data.uid, data.gid = uid, gid
        data.size = len(CONTENTS)
        data.pax_headers = {'mtime': '1700000000.123456700', 'atime': '1699999999.123456700'}
        archive.addfile(data, io.BytesIO(CONTENTS))
        hardlink = tarfile.TarInfo('hard')
        hardlink.type = tarfile.LNKTYPE
        hardlink.linkname = NAME
        archive.addfile(hardlink)
        if symlink:
            softlink = tarfile.TarInfo('dir/soft')
            softlink.type = tarfile.SYMTYPE
            softlink.linkname = '../' + NAME
            softlink.uid, softlink.gid = uid, gid
            archive.addfile(softlink)


class Archive(unittest.TestCase):
    def test_archive_formats_positioned_reads_and_rooted_restoration(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/archive","version":"0.1.0"}', encoding='utf-8')
            (root / 'src/main.ly').write_text(SOURCE, encoding='utf-8')
            tar_fixture(root / 'fixture.tar', symlink=os.name != 'nt')
            with zipfile.ZipFile(root / 'fixture.zip', 'w', compression=zipfile.ZIP_DEFLATED) as archive:
                with archive.open(NAME, 'w', force_zip64=True) as entry:
                    entry.write(CONTENTS)
            with tarfile.open(root / 'invalid.tar', 'w') as archive:
                archive.addfile(tarfile.TarInfo('../outside'))
            with tarfile.open(root / 'link-parent.tar', 'w') as archive:
                entry = tarfile.TarInfo('alias')
                entry.type = tarfile.SYMTYPE
                entry.linkname = '..'
                archive.addfile(entry)
                archive.addfile(tarfile.TarInfo('alias/new'))
            with tarfile.open(root / 'interrupted.tar', 'w') as archive:
                entry = tarfile.TarInfo('payload')
                entry.size = 131072
                archive.addfile(entry, io.BytesIO(bytes(entry.size)))

            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    app = executable(root / ('release' if flags else 'debug'))
                    built = subprocess.run([COMPILER, 'build', root, '-o', app, *flags], capture_output=True, timeout=60)
                    self.assertEqual(built.returncode, 0, built.stderr.decode())
                    assert_linkage(self, app)
                    run_dir = root / ('release-dir' if flags else 'debug-dir')
                    run_dir.mkdir()
                    for fixture in ('fixture.tar', 'fixture.zip', 'invalid.tar', 'link-parent.tar', 'interrupted.tar'):
                        (run_dir / fixture).write_bytes((root / fixture).read_bytes())
                    run = subprocess.run([app], capture_output=True, cwd=run_dir, env=isolated_environment(os.environ), timeout=20)
                    self.assertEqual(run.returncode, 0, run.stderr.decode())
                    with tarfile.open(run_dir / 'made.tar') as archive:
                        self.assertEqual(archive.extractfile(NAME).read(), CONTENTS)
                        self.assertEqual(archive.getmember('hard').linkname, NAME)
                        self.assertEqual(archive.getmember('dir/soft').linkname, '../' + NAME)
                        self.assertEqual(archive.getmember(NAME).pax_headers['mtime'], '1700000000.1234567')
                    with zipfile.ZipFile(run_dir / 'made.zip') as archive:
                        self.assertEqual(archive.read(NAME), CONTENTS)
                    self.assertIn(b'PK\x06\x06', (run_dir / 'made.zip').read_bytes())
                    for entry in ('invalid', 'link-parent', 'over-budget', 'outside'):
                        self.assertFalse((run_dir / entry).exists())
                    self.assertEqual(list(run_dir.glob('.lyra-archive-*')), [])
                    preserved = list((run_dir / 'rollback').iterdir())
                    self.assertEqual(len(preserved), 1)
                    self.assertTrue(preserved[0].name.startswith('.lyra-archive-'))
                    self.assertEqual([path.name for path in preserved[0].iterdir()], ['left-behind'])
                    if os.name != 'nt':
                        self.assertEqual(stat.S_IMODE((run_dir / 'restored-tar' / NAME).stat().st_mode), 0o640)


if __name__ == '__main__':
    unittest.main()
