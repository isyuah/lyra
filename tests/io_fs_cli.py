import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from platform_cli import WINDOWS, executable, running


COMPILER = Path(sys.argv.pop(1)).resolve()

REQUIRE = '''
import std.io.{IoError}
import std.io.{IoErrorKind}

fn require<T>(result: Result<T, IoError>): T {
    match result { Ok(value) => value, Err(error) => throw Exception(error.message()) }
}

fn hasError<T>(result: Result<T, IoError>, kind: IoErrorKind): Bool {
    match result { Err(error) => error.kind == kind, Ok(_) => false }
}
'''


class IoFs(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.package = Path(temporary.name)
        (self.package / 'src').mkdir()
        (self.package / 'lyra.json').write_text('{"name":"test/io-fs","version":"0.1.0"}', encoding='utf-8')

    def build(self, source):
        (self.package / 'src/main.ly').write_text(REQUIRE + source, encoding='utf-8')
        app = executable(self.package / 'app')
        result = subprocess.run([COMPILER, 'build', self.package, '-o', app], capture_output=True, timeout=45)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        return app

    def run_app(self, source, data=b'', expected_error=b''):
        result = subprocess.run([self.build(source)], input=data, capture_output=True, cwd=self.package, timeout=8)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, b'', expected_error))

    def test_buffers_lines_and_pipe_preserve_progress(self):
        self.run_app(r'''
import std.fs.{atomicWriteFrom}
import std.io.{BufferedWriter, ByteBuffer, ByteView, GrowingBuffer, LineScanner, MemoryReader, MutableByteView, PipeWriter, ReadResult, TransferFailure, copyAsync, pipe, readBytes, writeAll, writeAllAsync, writeBytes}

class FailedRead {
    pub fn readInto(destination: MutableByteView): ReadResult {
        destination.copyFrom(ByteView.of(b"partial")).unwrap()
        ReadResult.Failed(7, Error("input failed"))
    }
}

class AcceptedThenFailed(val sink: GrowingBuffer) {
    var first: Bool = true
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        val count = sink.writeSome(source)?
        if first { first = false; return Err(TransferFailure(count, Error("reported after accepting the whole range"))) }
        Ok(count)
    }
}

class AsyncSink(val sink: GrowingBuffer) {
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> { sink.writeSome(source) }
}

async fn send(writer: PipeWriter): Unit {
    defer writer.close()
    #assert((await writeAllAsync(writer, ByteView.of(b"abcdef"))).isOk())
}

async fn main(): Result<Unit, Error> {
    val lines = LineScanner(MemoryReader(b"ok\r\nlong\n\xff\nlast"), maxBytes: 4, bufferSize: 2)
    #assert(lines.readLine()? == Some("ok") && lines.readLine()? == Some("long"))
    #assert(lines.readLine().isErr() && lines.readLine()? == Some("last") && lines.readLine()? == None)
    val bounded = LineScanner(MemoryReader(b"too-long\nX\n"), maxBytes: 1, bufferSize: 2)
    #assert(bounded.readLine().isErr() && bounded.readLine()? == Some("X"))

    val collected = GrowingBuffer(16)
    val buffered = BufferedWriter(AcceptedThenFailed(collected), capacity: 3)
    writeAll(buffered, ByteView.of(b"one"))?
    #assert(match buffered.flush() { Err(problem) => problem.count == 3, Ok(_) => false })
    writeAll(buffered, ByteView.of(b"two"))?
    buffered.flush()?
    #assert(collected.snapshot() == b"onetwo")

    writeBytes("existing", b"old")?
    #assert(match atomicWriteFrom("existing", FailedRead()) { Err(error) => error.count == 7, Ok(_) => false })
    #assert(readBytes("existing")? == b"old")
    #assert(atomicWriteFrom("existing", MemoryReader(b"new"), sync: true, buffer: ByteBuffer(1))? == 3)
    #assert(readBytes("existing")? == b"new")

    val channel = pipe(capacity: 0, chunkBytes: 2)
    val output = GrowingBuffer(8)
    taskGroup {
        val _ = spawn send(channel.writer)
        #assert(match await copyAsync(channel.reader, AsyncSink(output), ByteBuffer(1)) {
            Ok(count) => count == 6,
            Err(_) => false,
        })
    }
    #assert(output.snapshot() == b"abcdef")
    Ok({})
}
''')

    def test_links_metadata_and_offset_io(self):
        self.run_app(r'''
import std.fs.{FileKind, Path, WindowsFileAttributes, chmod, chown, link, readlink, setWindowsAttributes, stat, symlink, utimes}
import std.io.{ByteBuffer, ByteView, File, SeekOrigin}
import std.os.{Platform, platform}
import std.time.{Instant}

async fn main(): Result<Unit, Error> {
    val output = File.openWrite("original")?
    output.write(b"abcd")?
    #assert(output.writeAt(1, ByteView.of(b"X"))? == 1)
    #assert(output.seek(0, SeekOrigin.Current)? == 4)
    output.write(b"e")?
    output.sync()?
    output.close()

    link("original", "hard")?
    val info = (stat("hard")?).unwrap()
    #assert(info.identity == (stat("original")?).unwrap().identity)
    #assert(info.identity != None && info.hardLinkCount == Some(2))
    val input = File.openRead("hard")?
    defer input.close()
    #assert((stat(input)?).identity == info.identity)
    #assert(input.read(1)? == Some(b"a"))
    val scratch = ByteBuffer(2)
    #assert(match input.readAt(3, scratch.writable()) { Data(2) => true, End(2) => true, _ => false })
    #assert(scratch.view().snapshot()? == b"de")
    #assert(input.read(1)? == Some(b"X"))

    val windows = platform() == Platform.Windows
    val nanos = if windows { 123456700 } else { 123456789 }
    val accessed = Instant.fromUnix(1699999999, nanos).unwrap()
    val modified = Instant.fromUnix(1700000000, nanos).unwrap()
    utimes("hard", accessed: Some(accessed), modified: Some(modified))?
    val timed = (stat("original")?).unwrap()
    #assert(timed.accessedAt == Some(accessed) && timed.modifiedAt == modified)
    if windows {
        #assert(timed.posix == None && timed.windows != None)
        #assert(hasError(chmod("original", 384), IoErrorKind.Unsupported))
        val name = Path.fromText("original")?
        setWindowsAttributes(name, WindowsFileAttributes(timed.windows.unwrap().bits | 2))?
        #assert((stat(name)?).unwrap().windows.unwrap().hidden)
        setWindowsAttributes(name, timed.windows.unwrap())?
    } else {
        val before = timed.posix.unwrap()
        chmod("hard", 416)?
        chown("hard", uid: Some(before.uid), gid: Some(before.gid))?
        val after = (stat("original")?).unwrap().posix.unwrap()
        #assert(after.mode == 416 && after.uid == before.uid && after.gid == before.gid)
    }

    match symlink("missing", "soft") {
        Ok(_) => {
            #assert(readlink("soft")? == "missing")
            #assert(stat("soft")? == None)
            #assert((stat("soft", followSymlinks: false)?).unwrap().kind == FileKind.Symlink)
            utimes("soft", modified: Some(modified), followSymlinks: false)?
            #assert((stat("soft", followSymlinks: false)?).unwrap().modifiedAt == modified)
        },
        Err(error) => { #assert(windows && error.kind == IoErrorKind.PermissionDenied, error.message()) },
    }
    Ok({})
}
''')

    def test_rooted_and_memory_filesystems_share_the_read_contract(self):
        self.run_app(r'''
import std.fs.{DirectoryFileSystem, FileKind, FileSystem, MemoryFileSystem, Path, ReadDirFileSystem, StatFileSystem, createInRoot, mkdirAll, readFrom, symlink}

fn directoryContract(listing: dyn ReadDirFileSystem, metadata: dyn StatFileSystem): Result<Unit, IoError> {
    val root = listing.readDir(".")?
    #assert(root.size == 1 && root[0].name == b"nested" && root[0].kind == Some(FileKind.Directory))
    #assert(root[0].text() == Some("nested"))
    val children = listing.readDir("nested")?
    #assert(children.size == 1 && children[0].name == b"entry" && children[0].kind == Some(FileKind.Regular))
    #assert((metadata.stat(".")?).unwrap().kind == FileKind.Directory)
    #assert((metadata.stat("nested/entry")?).unwrap().size == Some(4))
    #assert(metadata.stat("nested/missing")? == None)
    #assert(hasError(listing.readDir("nested/missing"), IoErrorKind.NotFound))
    #assert(listing.readDir("nested/entry").isErr())
    for path in ["", "nested/", "nested/./entry", "nested/../nested", "/nested", "nested\\entry", "drive:nested", "nested//entry"] {
        #assert(hasError(listing.readDir(path), IoErrorKind.Invalid))
        #assert(hasError(metadata.stat(path), IoErrorKind.Invalid))
    }
    Ok({})
}

async fn main(): Result<Unit, Error> {
    mkdirAll("base/nested")?
    val base = Path.fromText("base")?
    val output = createInRoot(base, "nested/entry")?
    output.write(b"data")?
    output.close()
    val host = DirectoryFileSystem(base)
    val directory = host as dyn FileSystem
    directoryContract(host as dyn ReadDirFileSystem, host as dyn StatFileSystem)?
    val metadata = (host.stat("nested/entry")?).unwrap()
    #assert(metadata.modifiedAt != None && metadata.identity != None && metadata.hardLinkCount == Some(1))
    #assert(readFrom(directory, "nested/entry", 4)? == b"data")
    val entry = directory.openRead("nested/entry")?
    entry.close()
    #assert(directory.openRead("nested/../nested/entry").isErr())
    #assert(directory.openRead("/nested/entry").isErr())
    #assert(directory.openRead("nested\\entry").isErr())
    #assert(createInRoot(base, "nested/entry").isErr())
    #assert(createInRoot(base, "../escape").isErr())
    if symlink("nested/entry", "base/alias").isOk() {
        #assert(directory.openRead("alias").isErr())
    }
    val memory = MemoryFileSystem()
    memory.put("nested/entry", b"data")?
    directoryContract(memory as dyn ReadDirFileSystem, memory as dyn StatFileSystem)?
    #assert((memory.stat("nested/entry")?).unwrap().modifiedAt == None)
    #assert(memory.put("nested", b"x").isErr() && memory.put("nested/entry/child", b"x").isErr())
    memory.putDirectory("empty")?
    #assert((memory.readDir("empty")?).size == 0)
    val opened = memory.openRead("nested/entry")?
    opened.close()
    #assert(readFrom(memory as dyn FileSystem, "nested/entry", 4)? == b"data")
    #assert(readFrom(memory as dyn FileSystem, "nested/entry", 3).isErr())
    #assert(hasError(memory.openRead("absent"), IoErrorKind.NotFound))
    Ok({})
}
''')

    def test_rooted_directory_metadata_and_no_follow(self):
        base = self.package / 'base'
        outside = self.package / 'outside'
        base.mkdir()
        outside.mkdir()
        (outside / 'secret').write_bytes(b'outside')
        portal = base / 'portal'
        if os.name == 'nt':
            link = subprocess.run(['cmd.exe', '/d', '/c', 'mklink', '/j', str(portal), str(outside)], capture_output=True, timeout=10)
            self.assertEqual(link.returncode, 0, link.stderr.decode(errors='replace'))
        else:
            portal.symlink_to(outside, target_is_directory=True)
            path = os.fsencode(base) + b'/raw-\xff'
            with open(path, 'wb') as output:
                output.write(b'raw')
        self.run_app(r'''
import std.fs.{DirectoryFileSystem, FileKind, Path, utimes}
import std.os.{Platform, platform}
import std.time.{Instant}

async fn main(): Result<Unit, Error> {
    val system = DirectoryFileSystem(Path.fromText("base/")?)
    val listed = system.readDir(".")?
    var link = false
    var raw = false
    for entry in listed {
        if entry.name == b"portal" { link = entry.kind == Some(FileKind.Symlink) }
        if entry.name == b"raw-\xff" { raw = entry.kind == Some(FileKind.Regular) && entry.text() == None }
    }
    #assert(link)
    #assert(raw == (platform() == Platform.Linux))
    #assert((system.stat("portal")?).unwrap().kind == FileKind.Symlink)
    #assert(system.openRead("portal/secret").isErr())
    #assert(system.readDir("portal").isErr())
    #assert(system.stat("portal/secret").isErr())
    val linkedRoot = DirectoryFileSystem(Path.fromText("base/portal/")?)
    #assert(linkedRoot.readDir(".").isErr() && linkedRoot.stat(".").isErr())
    val modified = Instant.fromUnix(2200000000, 123456700).unwrap()
    utimes("outside/secret", modified: Some(modified))?
    val outside = DirectoryFileSystem(Path.fromText("outside")?)
    #assert((outside.stat("secret")?).unwrap().modifiedAt == Some(modified))
    Ok({})
}
''')

    def test_native_paths_split_and_replace_without_losing_root_or_bytes(self):
        self.run_app(r'''
import std.fs.{Path}
import std.os.{Platform, platform}

async fn main(): Result<Unit, Error> {
    val archive = Path.fromText("base//./part/../archive.tar.gz")?
    val parts = archive.components()
    #assert(parts.size == 5 && parts[0] == b"base" && parts[1] == b"." && parts[2] == b"part")
    #assert(parts[3] == b".." && parts[4] == b"archive.tar.gz")
    #assert(archive.prefix() == None && archive.root() == None && !archive.isAbsolute())
    #assert(archive.name() == Some(b"archive.tar.gz"))
    #assert(archive.stem() == Some(b"archive.tar") && archive.extension() == Some(b".gz"))
    #assert(archive.parent().unwrap().bytes() == b"base//./part/..")
    val expected = (Path.fromText("base")?).join(Path.fromText("archive.tar.gz")?)
    #assert(archive.normalized().bytes() == expected.bytes())
    #assert((archive.withName(b"new")?).bytes() == b"base//./part/../new")
    #assert((archive.withExtension(b".xz")?).bytes() == b"base//./part/../archive.tar.xz")
    #assert((archive.withExtension(b"")?).bytes() == b"base//./part/../archive.tar")
    #assert(hasError(archive.withName(b"../escape"), IoErrorKind.Invalid))
    #assert(hasError(archive.withName(b".."), IoErrorKind.Invalid))
    #assert(hasError(archive.withExtension(b"zip"), IoErrorKind.Invalid))
    #assert(hasError(archive.withExtension(b".x/y"), IoErrorKind.Invalid))
    #assert(hasError(archive.withExtension(b".x\0y"), IoErrorKind.Invalid))

    val hidden = Path.fromText(".profile")?
    #assert(hidden.stem() == Some(b".profile") && hidden.extension() == None)
    #assert((hidden.withExtension(b".bak")?).bytes() == b".profile.bak")
    val dot = Path.fromText("name.")?
    #assert(dot.stem() == Some(b"name") && dot.extension() == Some(b"."))
    #assert((dot.withExtension(b"")?).bytes() == b"name")
    val up = Path.fromText("..")?
    #assert(up.stem() == Some(b"..") && up.extension() == None)
    #assert(hasError(up.withExtension(b".txt"), IoErrorKind.Invalid))

    val directory = Path.fromText("base//")?
    #assert(directory.name() == None && directory.stem() == None && directory.extension() == None)
    #assert(directory.parent().unwrap().bytes() == b"base")
    #assert((directory.withName(b"entry")?).bytes() == b"base//entry")
    #assert(hasError(directory.withExtension(b".txt"), IoErrorKind.Invalid))

    if platform() == Platform.Windows {
        val driveRelative = Path.fromText(r"C:folder\entry")?
        #assert(driveRelative.prefix() == Some(b"C:") && driveRelative.root() == None && !driveRelative.isAbsolute())
        #assert(driveRelative.components().size == 2 && driveRelative.components()[0] == b"folder")
        #assert((Path.fromText("C:entry")?).parent().unwrap().bytes() == b"C:")
        val drive = Path.fromText(r"C:\entry")?
        #assert(drive.root().unwrap().bytes() == b"C:\\" && drive.isAbsolute())
        #assert(drive.parent().unwrap().bytes() == b"C:\\")
        val rootRelative = Path.fromText(r"\entry")?
        #assert(rootRelative.prefix() == None && rootRelative.root().unwrap().bytes() == b"\\")
        #assert(!rootRelative.isAbsolute())
        #assert(hasError(drive.withName(b"D:other"), IoErrorKind.Invalid))
        #assert(hasError(drive.withName(b"\xff"), IoErrorKind.InvalidUtf8))
        val stream = (Path.fromText(r".\a:stream")?).normalized()
        #assert(stream.prefix() == None && stream.bytes() == b".\\a:stream")

        val unc = Path.fromText(r"\\host\share\folder\entry")?
        #assert(unc.prefix() == Some(b"\\\\host\\share") && unc.isAbsolute())
        #assert(unc.root().unwrap().bytes() == b"\\\\host\\share\\")
        #assert(unc.components().size == 2 && unc.components()[0] == b"folder")
        val share = Path.fromText(r"\\host\share")?
        #assert(share.parent() == None && share.name() == None && share.components().size == 0)
        #assert((share.withName(b"entry")?).bytes() == b"\\\\host\\share\\entry")
        val above = Path.fromText(r"\\host\share\a\..\..\entry")?
        #assert(above.normalized().bytes() == b"\\\\host\\share\\entry")
        val extended = Path.fromText(r"\\?\UNC\host\share\entry")?
        #assert(extended.prefix() == Some(b"\\\\?\\UNC\\host\\share"))
        #assert(extended.root().unwrap().bytes() == b"\\\\?\\UNC\\host\\share\\")
    } else {
        val native = Path.fromBytes(b"/tmp/\xff/\xfe.txt")?
        #assert(native.prefix() == None && native.root().unwrap().bytes() == b"/" && native.isAbsolute())
        #assert(native.text() == None && native.components()[1] == b"\xff")
        #assert(native.stem() == Some(b"\xfe") && native.extension() == Some(b".txt"))
        #assert(native.parent().unwrap().bytes() == b"/tmp/\xff")
        #assert((native.withName(b"\xfd\\new")?).bytes() == b"/tmp/\xff/\xfd\\new")
        #assert((native.withExtension(b".\xfc")?).bytes() == b"/tmp/\xff/\xfe.\xfc")
        #assert((Path.fromBytes(b"/tmp//\xff/../\xfe")?).normalized().bytes() == b"/tmp/\xfe")
    }
    Ok({})
}
''')

    def test_native_paths_work_through_file_operations(self):
        self.run_app(r'''
import std.fs.{Path, atomicWrite, atomicWriteFrom, copy, cwd, cwdPath, exists, isDir, mkdirAll, removeFile, rename}
import std.io.{File, MemoryReader}
import std.os.{Platform, platform}

async fn main(): Result<Unit, Error> {
    val working = cwdPath()?
    #assert(working.isAbsolute() && working.text() == Some(cwd()?))
    val dir = Path.fromBytes(if platform() == Platform.Linux { b"\xffdir/nested" } else { b"目录/nested" })?
    mkdirAll(dir)?
    #assert(isDir(dir)?)
    val source = dir.join(Path.fromText("source")?)
    val duplicate = dir.join(Path.fromText("duplicate")?)
    val target = dir.join(Path.fromText("target")?)
    atomicWrite(source, b"old")?
    #assert(atomicWriteFrom(source, MemoryReader(b"new"))? == 3)
    copy(source, duplicate)?
    rename(duplicate, target)?
    #assert(!(exists(duplicate)?) && exists(target)?)
    val output = File.openAppend(target.bytes())?
    output.write(b" tail")?
    output.close()
    val input = File.openRead(target.bytes())?
    defer input.close()
    #assert(input.read()? == Some(b"new tail"))
    removeFile(source)?
    Ok({})
}
''')

    def test_canonical_relative_and_file_uri_paths(self):
        folder = self.package / 'actual'
        folder.mkdir()
        (folder / 'folder').mkdir()
        (folder / 'file name#%.txt').write_bytes(b'payload')
        portal = self.package / 'portal'
        if os.name == 'nt':
            link = subprocess.run(['cmd.exe', '/d', '/c', 'mklink', '/j', str(portal), str(folder)], capture_output=True, timeout=10)
            self.assertEqual(link.returncode, 0, link.stderr.decode(errors='replace'))
        else:
            portal.symlink_to(folder / 'folder', target_is_directory=True)
            with open(os.fsencode(folder) + b'/raw-\xff', 'wb') as output:
                output.write(b'raw')
        self.run_app(r'''
import std.fs.{Path, cwdPath}
import std.os.{Platform, platform}
import std.text.{StringOps}

async fn main(): Result<Unit, Error> {
    val windows = platform() == Platform.Windows
    val spelling = if windows { "portal/file name#%.txt" } else { "portal/../file name#%.txt" }
    val path = Path.fromText(spelling)?
    val actual = (Path.fromText("actual/file name#%.txt")?).canonicalize()?
    #assert(actual.isAbsolute() && (path.canonicalize()?).equals(actual))
    #assert(hasError((Path.fromText("absent")?).canonicalize(), IoErrorKind.NotFound))
    val base = ((cwdPath()?).join(Path.fromText("actual/folder")?)).canonicalize()?
    val relative = (actual.relativeTo(base)?).components()
    #assert(relative.size == 2 && relative[0] == b".." && relative[1] == b"file name#%.txt")
    #assert((base.relativeTo(base)?).bytes() == b".")
    #assert(hasError(actual.relativeTo(Path.fromText("actual")?), IoErrorKind.Invalid))
    #assert(hasError((Path.fromText("elsewhere")?).relativeTo(Path.fromText("../ancestors")?), IoErrorKind.Invalid))
    val sharedParent = ((Path.fromText("../one/dir/../two")?).relativeTo(Path.fromText("../one/three")?)?).components()
    #assert(sharedParent.size == 2 && sharedParent[0] == b".." && sharedParent[1] == b"two")

    val uri = actual.toFileUri()?
    #assert(uri.scheme() == Some("file") && uri.path().endsWith("/file%20name%23%25.txt"))
    #assert((Path.fromFileUri(uri)?).equals(actual))
    #assert(hasError(path.toFileUri(), IoErrorKind.Invalid))
    for invalid in ["https://host/file", "file:relative", "file:///a%2Fb", "file:///a%00b", "file:///a%", "file://user@host/share",
        "file://host:1/share", "file:///a?", "file:///a#"] {
        #assert(hasError(Path.fromFileUri(invalid), IoErrorKind.Invalid), invalid)
    }

    if windows {
        val drive = Path.fromText(r"C:\one\part")?
        #assert((drive.toFileUri()?).toString() == "file:///C:/one/part")
        #assert((Path.fromFileUri("FILE://LOCALHOST/C:/one/part")?).equals(drive))
        #assert((Path.fromFileUri("file:/C:/one/part")?).equals(drive))
        #assert((drive.relativeTo(Path.fromText("c:/one/other")?)?).bytes() == b"..\\part")
        #assert(hasError(drive.relativeTo(Path.fromText(r"D:\one\other")?), IoErrorKind.Invalid))
        #assert(hasError(drive.relativeTo(Path.fromText(r"\one\other")?), IoErrorKind.Invalid))
        val share = Path.fromText(r"\\Server\Share\目录\data")?
        val shareUri = share.toFileUri()?
        #assert(shareUri.toString() == "file://Server/Share/%E7%9B%AE%E5%BD%95/data")
        #assert((Path.fromFileUri(shareUri)?).equals(share))
        #assert(((Path.fromText(r"\\?\UNC\Server\Share\目录\data")?).toFileUri()?).toString() == shareUri.toString())
        #assert(((Path.fromText(r"\\?\C:\one\part")?).toFileUri()?).toString() == "file:///C:/one/part")
        #assert((share.relativeTo(Path.fromText("//server/SHARE/目录")?)?).bytes() == b"data")
        #assert(hasError(share.relativeTo(Path.fromText(r"\\Server\Other\目录")?), IoErrorKind.Invalid))
        #assert(hasError(Path.fromFileUri("file:///C:/one%5Cpart"), IoErrorKind.Invalid))
        #assert(hasError(Path.fromFileUri("file:///C:/one%FFpart"), IoErrorKind.InvalidUtf8))
    } else {
        val raw = (Path.fromBytes(b"actual/raw-\xff")?).canonicalize()?
        #assert(raw.text() == None && raw.name() == Some(b"raw-\xff"))
        #assert((raw.relativeTo(actual.parent().unwrap())?).bytes() == b"raw-\xff")
        val bytes = Path.fromBytes(b"/tmp/a\\b-\xff")?
        #assert((bytes.toFileUri()?).toString() == "file:///tmp/a%5Cb-%FF")
        #assert((Path.fromFileUri("FILE://LOCALHOST/tmp/a%5Cb-%ff")?).equals(bytes))
        #assert((Path.fromFileUri("file:/tmp/a%5Cb-%FF")?).equals(bytes))
        #assert(hasError(Path.fromFileUri("file://remote/tmp/data"), IoErrorKind.Invalid))
    }
    Ok({})
}
''')

    def test_glob_matches_native_paths_without_following_links(self):
        root = self.package / 'tree'
        for name in ('a.ly', 'sub/b.ly', 'sub/deep/c.ly', 'sub/sub/d.ly', '.hidden/e.ly',
                     'sub/.ignored.ly', 'sub/UP.LY', '🦊7.txt', '[name].txt'):
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        try:
            (root / 'linked').symlink_to(root / 'sub', target_is_directory=True)
        except OSError:
            if not WINDOWS:
                raise
        if not WINDOWS:
            with open(os.fsencode(root) + b'/\xff.raw', 'wb'):
                pass
        self.run_app(r'''
import std.fs.{Path, glob}
import std.os.{Platform, platform}

fn main(): Unit {
    val root = require(Path.fromText("tree"))
    val paths = require(glob("**/[a-d].ly", root))
    #assert(paths.size == 4)
    #assert(paths[0].name() == Some(b"a.ly") && paths[1].name() == Some(b"b.ly"))
    #assert(paths[2].name() == Some(b"c.ly") && paths[3].name() == Some(b"d.ly"))
    #assert(require(glob("**/**/sub/**/*.ly", root)).size == 3)
    #assert(require(glob("**/*.ly", root, includeHidden: true)).size == 6)
    #assert(require(glob(".hidden/*.ly", root)).size == 1)
    #assert(require(glob("**/[!ab].ly", root)).size == 2)
    #assert(require(glob("?[0-9].txt", root))[0].text() == Some("🦊7.txt"))
    #assert(require(glob(r"\[name\].txt", root))[0].text() == Some("[name].txt"))
    #assert(require(glob("*", root)).size >= 4)
    #assert(require(glob("linked/**/*.ly", root)).size == 0)
    if platform() == Platform.Linux {
        #assert(require(glob("linked", root)).size == 1)
        #assert(require(glob("?.raw", root))[0].bytes() == b"\xff.raw")
    }
    for pattern in ["", "/absolute", "a/../b", "a//b", "[z-a]", "["] {
        #assert(hasError(glob(pattern, root), IoErrorKind.Invalid))
    }
    #assert(hasError(glob("*", require(Path.fromText("missing"))), IoErrorKind.NotFound))
}
''')

    def test_whole_file_locks_contend_across_processes_and_release_on_cancel(self):
        app = self.build(r'''
import std.fs.{FileLockMode, Path, tryFileLock, withFileLock, withFileLockAsync}
import std.io.{readLine, stdout}
import std.os.{args}
import std.task.{withTimeout}

async fn main(): Result<Unit, Error> {
    val path = Path.fromText("sidecar")?
    val role = (args()?)[0]
    if role == "holder" {
        val lock = (tryFileLock(path, create: true)?).unwrap()
        defer lock.close()
        print("ready")
        stdout().flush()?
        val _ = readLine()?
        return Ok({})
    }
    if role == "contender" {
        #assert(tryFileLock(path)? == None && tryFileLock(path, FileLockMode.Shared)? == None)
        #assert(hasError(withFileLock<Unit>(path, () => { Ok({}) }), IoErrorKind.Busy))
        val outcome = awaitOutcome(withTimeout(100, withFileLockAsync<Unit>(path, async (): Result<Unit, IoError> => {
            throw Exception("entered an unavailable lock")
        })))
        #assert(match outcome { Cancelled(errors) => errors.size == 0, _ => false })
        return Ok({})
    }
    val created = Path.fromText("new-sidecar")?
    #assert(hasError(tryFileLock(created), IoErrorKind.NotFound))
    (tryFileLock(created, FileLockMode.Shared, create: true)?).unwrap().close()
    val first = (tryFileLock(path, FileLockMode.Shared)?).unwrap()
    val second = (tryFileLock(path, FileLockMode.Shared)?).unwrap()
    #assert(tryFileLock(path)? == None)
    first.close()
    #assert(tryFileLock(path)? == None)
    second.close()
    second.close()

    try {
        val _ = withFileLock<Unit>(path, () => { throw Exception("failed under lock") })
    } catch error: Exception { #assert(error.message == "failed under lock") }

    val entered = Channel<Unit>(0)
    val scoped = spawn withFileLockAsync<Unit>(path, async (): Result<Unit, IoError> => {
        #assert(tryFileLock(path)? == None)
        await entered.send({})
        await sleepMs(30000)
        Ok({})
    })
    val _ = await entered.receive()
    scoped.cancel()
    #assert(match awaitOutcome(scoped) { Cancelled(errors) => errors.size == 0, _ => false })
    val held = (tryFileLock(path)?).unwrap()
    val waiting = spawn withFileLockAsync<Int>(path, async (): Result<Int, IoError> => { Ok(7) })
    await sleepMs(60)
    held.close()
    #assert((await waiting)? == 7)
    (tryFileLock(path)?).unwrap().close()
    Ok({})
}
''')
        lock = self.package / 'sidecar'
        lock.write_bytes(b'original')
        with running([app, 'holder'], cwd=self.package) as (holder, output):
            self.assertEqual(output.line(), b'ready\n', holder.poll())
            result = subprocess.run([app, 'contender'], cwd=self.package, capture_output=True, timeout=8)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            holder.stdin.write(b'now\n')
            holder.stdin.flush()
            self.assertEqual(holder.wait(timeout=8), 0, holder.stderr.read().decode())
        result = subprocess.run([app, 'released'], cwd=self.package, capture_output=True, timeout=8)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(lock.read_bytes(), b'original')
        self.assertEqual((self.package / 'new-sidecar').read_bytes(), b'')

    def test_file_mapping_uses_scoped_ranges_and_caller_buffers(self):
        self.run_app(r'''
import std.fs.{MappedFile, Path, WritableMappedFile, atomicWrite, withMappedFile, withWritableMappedFile}
import std.io.{ByteBuffer, ByteView, File, ReadResult}
import std.os.{Platform, platform}

async fn main(): Result<Unit, Error> {
    val path = Path.fromBytes(if platform() == Platform.Linux { b"mapping-\xff" } else { b"mapping-目录" })?
    atomicWrite(path, b"0123456789")?
    val buffer = ByteBuffer(7)
    val escaped = withMappedFile<MappedFile>(path, (mapped: MappedFile): Result<MappedFile, IoError> => {
        #assert(mapped.size() == 5)
        #assert(match mapped.readAt(2, buffer.writable(1, 7)) { End(3) => true, _ => false })
        #assert(buffer.view().snapshot()? == b"\x00345\x00\x00\x00")
        #assert(match mapped.readAt(5, buffer.writable()) { End(0) => true, _ => false })
        #assert(match mapped.readAt(-1, buffer.writable()) {
            Failed(0, error) => (error.original as? IoError).unwrap().kind == IoErrorKind.Invalid,
            _ => false,
        })
        Ok(mapped)
    }, offset: 1, length: Some(5))?
    #assert(match escaped.readAt(0, buffer.writable()) {
        Failed(0, error) => (error.original as? IoError).unwrap().kind == IoErrorKind.Closed,
        _ => false,
    })
    withWritableMappedFile<Unit>(path, (mapped: WritableMappedFile): Result<Unit, IoError> => {
        #assert(mapped.size() == 4 && mapped.writeAt(1, ByteView.of(b"XY")).unwrap() == 2)
        #assert(match mapped.writeAt(3, ByteView.of(b"ab")) { Err(failure) => failure.count == 0, _ => false })
        #assert(mapped.writeAt(4, ByteView.of(b"")).unwrap() == 0)
        mapped.sync()?
        Ok({})
    }, offset: 3, length: Some(4))?
    val file = File.openRead(path.bytes())?
    defer file.close()
    #assert(file.read()? == Some(b"0123XY6789"))
    val readEmpty = (mapped: MappedFile): Result<Unit, IoError> => {
        #assert(mapped.size() == 0)
        #assert(match mapped.readAt(0, buffer.writable()) { End(0) => true, _ => false })
        Ok({})
    }
    withMappedFile<Unit>(path, readEmpty, offset: 10)?
    #assert(hasError(withMappedFile<Unit>(path, readEmpty, offset: 11), IoErrorKind.Invalid))
    #assert(hasError(withMappedFile<Unit>(path, readEmpty, length: Some(-1)), IoErrorKind.Invalid))
    #assert(hasError(withMappedFile<Unit>(path, readEmpty, length: Some(11)), IoErrorKind.Invalid))
    #assert(hasError(withMappedFile<Unit>(Path.fromText("absent")?, readEmpty), IoErrorKind.NotFound))
    withMappedFile<Unit>(path, readEmpty, length: Some(0))?

    var released: MappedFile? = None
    try {
        withMappedFile<Unit>(path, (mapped: MappedFile): Result<Unit, IoError> => {
            released = Some(mapped)
            throw Exception("mapping callback failed")
        }).unwrap()
    } catch error: Exception { #assert(error.message == "mapping callback failed") }
    #assert(match released.unwrap().readAt(0, buffer.writable()) {
        Failed(0, error) => (error.original as? IoError).unwrap().kind == IoErrorKind.Closed,
        _ => false,
    })

    if platform() == Platform.Linux {
        withMappedFile<Unit>(path, (mapped: MappedFile): Result<Unit, IoError> => {
            val truncated = File.openWrite(path.bytes())?
            truncated.close()
            #assert(match mapped.readAt(0, buffer.writable()) { Failed(0, _) => true, _ => false })
            Ok({})
        })?
    }
    Ok({})
}
''')

    def test_file_and_directory_watch_cancellation_overflow_and_native_names(self):
        self.run_app(r'''
import std.fs.{FileWatcher, Path, WatchEvent, atomicWrite, mkdir, removeFile, withDirectoryWatch, withFileWatch}
import std.os.{Platform, platform}
import std.task.{withTimeout}

async fn waitName(watch: FileWatcher, name: Bytes, created: Bool): Result<Unit, IoError> {
    while true {
        match (await watch.next())? {
            Created(path) => { if created && path.bytes() == name { return Ok({}) } },
            Removed(path) => { if !created && path.bytes() == name { return Ok({}) } },
            _ => {},
        }
    }
    Ok({})
}

async fn main(): Result<Unit, Error> {
    val directory = Path.fromText("observed")?
    mkdir(directory)?
    val name = if platform() == Platform.Linux { b"native-\xff" } else { b"文件🙂" }
    val file = directory.join(Path.fromBytes(name)?)
    val watch = await withFileWatch<FileWatcher>(file, async (watch: FileWatcher): Result<FileWatcher, IoError> => {
        #assert(match awaitOutcome(withTimeout(30, watch.next())) { Cancelled(_) => true, _ => false })
        atomicWrite(directory.join(Path.fromText("ignored")?), b"other")?
        val receiving = parallel { await watch.next() }
        atomicWrite(file, b"content")?
        #assert(match (await receiving)? { Created(path) => path.bytes() == name, _ => false })
        atomicWrite(file, b"replacement")?
        (await waitName(watch, name, true))?
        removeFile(file)?
        (await waitName(watch, name, false))?
        Ok(watch)
    })?
    #assert(hasError(await watch.next(), IoErrorKind.Closed))

    val watchDir = async (watch: FileWatcher): Result<Unit, IoError> => {
        for index in 0..<48 { mkdir(directory.join(Path.fromText("entry-${index}")?))? }
        var rescan = false
        while !rescan {
            rescan = match (await watch.next())? { Rescan => true, _ => false }
        }
        val after = Path.fromText("after-overflow")?
        mkdir(directory.join(after))?
        await waitName(watch, after.bytes(), true)
    }
    (await withDirectoryWatch<Unit>(directory, watchDir, capacity: 1))?
    #assert(hasError(await withDirectoryWatch<Unit>(directory, watchDir, capacity: 0), IoErrorKind.Invalid))
    #assert(hasError(await withDirectoryWatch<Unit>(Path.fromText("absent")?, watchDir), IoErrorKind.NotFound))

    val entered = Channel<FileWatcher>(0)
    val scoped = spawn withDirectoryWatch<Unit>(directory, async (watch: FileWatcher): Result<Unit, IoError> => {
        await entered.send(watch)
        val _ = (await watch.next())?
        Ok({})
    })
    val alias = (await entered.receive()).unwrap()
    scoped.cancel()
    #assert(match awaitOutcome(scoped) { Cancelled(errors) => errors.size == 0, _ => false })
    #assert(hasError(await alias.next(), IoErrorKind.Closed))
    Ok({})
}
''')

    def test_stdin_and_files_consume_bad_lines_and_share_their_cursor(self):
        data = '🙂\r\n'.encode() + b'12345\r\n' + b'x' * 130000 + b'\n\xff\n\nz\0\r\nlit\r'
        (self.package / '有界 输入.txt').write_bytes(data)
        self.run_app(r'''
import std.io.{File}
import std.io.{LineReader}
import std.io.{readLine}

fn remainingLines(reader: LineReader): Unit {
    #assert(hasError(reader.readLine(), IoErrorKind.LineTooLong), "one byte over limit")
    #assert(hasError(reader.readLine(), IoErrorKind.LineTooLong), "drain long line without splitting it")
    #assert(hasError(reader.readLine(), IoErrorKind.InvalidUtf8), "invalid UTF-8 is not EOF")
    #assert(require(reader.readLine()) == Some(""), "blank line")
    #assert(require(reader.readLine()) == Some("z\0"), "embedded NUL")
    #assert(require(reader.readLine()) == Some("lit\r"), "last line keeps its final CR without LF")
    #assert(require(reader.readLine()) == None && require(reader.readLine()) == None, "EOF is stable")
}

fn main(): Unit {
    #assert(hasError(readLine(0), IoErrorKind.Invalid), "invalid limit does not consume input")
    #assert(require(readLine(maxBytes: 4)) == Some("🙂"), "byte limit excludes CRLF")
    remainingLines(require(LineReader.stdin(4)))
    val file = require(File.openRead("有界 输入.txt"))
    defer file.close()
    #assert(hasError(LineReader.fromFile(file, -1), IoErrorKind.Invalid), "reject negative size")
    val first = require(LineReader.fromFile(file, 4))
    #assert(require(first.readLine()) == Some("🙂"), "decode UTF-8 from file")
    remainingLines(require(LineReader.fromFile(file, 4)))
    #assert(require(file.seek(0)) == 0, "seek clears file EOF")
    #assert(require(file.read(6)) == Some(b"🙂\r\n"), "bytes share the line cursor")
    #assert(hasError(first.readLine(), IoErrorKind.LineTooLong), "reader uses the repositioned handle")
    file.close()
    #assert(hasError(first.readLine(), IoErrorKind.Closed), "reader observes handle closure")
}
''', data)

    def test_append_and_64_bit_seek_preserve_bytes_and_report_errors(self):
        self.run_app(r'''
import std.io.{File}
import std.io.{SeekOrigin}
import std.io.{readBytes}
import std.io.{readFile}
import std.io.{writeError}
import std.io.{writeFile}

fn main(): Unit {
    val path = "追加 文件🙂"
    require(writeFile(path, "首\0"))
    #assert(require(readFile(path)) == "首\0", "text round trip")
    #assert(hasError(readFile(path + "\0x"), IoErrorKind.Invalid), "NUL path is invalid")
    val append = require(File.openAppend(path))
    defer append.close()
    #assert(require(append.seek(0)) == 0, "seek on append handle")
    require(append.write(b"\xffx"))
    require(append.flush())
    append.close()
    #assert(require(readBytes(path)) == b"首\0\xffx", "append does not overwrite")
    #assert(hasError(readFile(path), IoErrorKind.InvalidUtf8), "typed text failure")
    val input = require(File.openRead(path))
    defer input.close()
    #assert(require(input.seek(4294967301)) == 4294967301, "64-bit file offset without writing a sparse file")
    #assert(require(input.seek(-1, origin: SeekOrigin.Current)) == 4294967300, "relative offset")
    #assert(require(input.seek(-2, origin: SeekOrigin.End)) == 4, "offset from end")
    #assert(require(input.read()) == Some(b"\xffx"), "read from target offset")
    #assert(require(input.read()) == None, "byte EOF")
    input.close()
    #assert(hasError(input.seek(0), IoErrorKind.Closed), "closed seek")
    val newFile = require(File.openAppend("new.txt"))
    newFile.close()
    #assert(require(readFile("new.txt")) == "", "append creates a missing file")
    require(writeError("stderr\0"))
}
''', expected_error=b'stderr\0')

    def test_directory_snapshot_temp_file_and_atomic_replace(self):
        if os.name == 'nt':
            path_cases = r'''
    #assert(pathJoin(r"C:\base", r"\kid") == r"C:\kid", "rooted path keeps drive")
    #assert(pathJoin(r"C:base", r"d:other") == r"d:other", "different drive replaces base")
    #assert(pathJoin(r"C:base", r"c:kid") == r"C:base\kid", "same drive relative path")
    #assert(pathJoin(r"\\host\share\base", r"\kid") == r"\\host\share\kid", "UNC root")
'''
        else:
            path_cases = r'''
    #assert(pathJoin("left", "/absolute", "next") == "/absolute/next", "absolute replaces base")
    #assert(pathJoin("left", r"a\b") == r"left/a\b", "POSIX backslash is not a separator")
'''
        self.run_app(r'''
import std.fs.{atomicWrite}
import std.fs.{createTempFile}
import std.fs.{listDir}
import std.fs.{mkdirAll}
import std.fs.{pathJoin}
import std.fs.{removeFile}
import std.io.{readBytes}

fn contains(values: List<String>, name: String): Bool {
    for value in values { if value == name { return true } }
    false
}

fn main(): Unit {
''' + path_cases + r'''
    #assert(pathJoin("", "", "one", "") == "one", "empty segments")
    val directory = pathJoin("发布 文件", "测试🙂")
    require(mkdirAll(directory))
    require(mkdirAll(directory))
    val target = pathJoin(directory, "target.bin")
    require(atomicWrite(target, b"old"))
    require(atomicWrite(target, b"\0new\xff"))
    #assert(require(readBytes(target)) == b"\0new\xff", "replace existing file completely")
    #assert(match mkdirAll(target) { Err(error) => error.code() != None, _ => false }, "file is not a directory")
    val first = require(createTempFile(directory, prefix: "临时 "))
    val second = require(createTempFile(directory, prefix: "临时 "))
    #assert(first.path != second.path, "exclusive creation")
    require(first.file.write(b"first"))
    require(second.file.write(b"second"))
    first.file.close()
    second.file.close()
    #assert(require(readBytes(first.path)) == b"first" && require(readBytes(second.path)) == b"second", "temp handles match paths")
    #assert(hasError(createTempFile(directory, prefix: "../bad"), IoErrorKind.Invalid), "prefix not a subpath")
    require(removeFile(first.path))
    require(removeFile(second.path))
    val occupied = pathJoin(directory, "subdir")
    require(mkdirAll(occupied))
    #assert(match atomicWrite(occupied, b"keep directory") { Err(error) => error.code() != None, _ => false }, "failed replacement is reported")
    val names = require(listDir(directory))
    #assert(names.size() == 2 && contains(names, "target.bin") && contains(names, "subdir"), "no leftover temp and names are relative")
    #assert(hasError(listDir(directory + "\0other"), IoErrorKind.Invalid), "NUL path is invalid")
}
''')

    @unittest.skipIf(os.name == 'nt', 'Windows filenames are Unicode')
    def test_non_utf8_entry_is_an_error_not_a_truncated_snapshot(self):
        directory = self.package / 'invalid'
        directory.mkdir()
        with open(os.fsencode(directory) + b'/\xff', 'wb'):
            pass
        self.run_app('''
import std.fs.{listDir}

fn main(): Unit {
    #assert(hasError(listDir("invalid"), IoErrorKind.InvalidUtf8), "do not drop non-UTF-8 names")
}
''')

    def test_stat_and_explicit_overwrite_keep_file_contents(self):
        self.run_app(r'''
import std.fs.{FileKind, copy, cwd, exists, isDir, mkdirAll, pathJoin, removeDir, removeFile, rename, stat}
import std.io.{readBytes, writeBytes}

fn main(): Unit {
    val folder = "复制 目录🙂"
    require(mkdirAll(folder))
    val source = pathJoin(folder, "来源.txt")
    val target = pathJoin(folder, "目标.txt")
    #assert(!require(exists(source)) && !require(isDir(source)))
    #assert(require(stat(source)) == None)
    #assert(require(isDir(pathJoin(require(cwd()), folder))))
    require(writeBytes(source, b"content\0"))
    require(writeBytes(target, b"original"))
    #assert(match require(stat(source)) { Some(info) => info.kind == FileKind.Regular && info.size == 8, None => false })
    #assert(match copy(source, target) { Err(_) => true, Ok(_) => false })
    #assert(match rename(source, target) { Err(_) => true, Ok(_) => false })
    #assert(require(readBytes(source)) == b"content\0" && require(readBytes(target)) == b"original")
    require(copy(source, target, replace: true))
    #assert(require(readBytes(target)) == b"content\0")
    require(writeBytes(source, b"moved"))
    require(rename(source, target, replace: true))
    #assert(!require(exists(source)) && require(readBytes(target)) == b"moved")
    require(rename(target, source))
    #assert(require(exists(source)) && !require(exists(target)))
    #assert(match removeDir(folder) { Err(_) => true, Ok(_) => false })
    #assert(hasError(exists("\0"), IoErrorKind.Invalid))
    require(removeFile(source))
    require(removeDir(folder))
    #assert(!require(exists(folder)))
}
''')

    @unittest.skipIf(os.name == 'nt', 'creating symlinks may require Windows developer mode')
    def test_stat_can_inspect_dangling_symlinks(self):
        (self.package / 'dangling').symlink_to('absent')
        self.run_app('''
import std.fs.{FileKind, exists, stat}

fn main(): Unit {
    #assert(!require(exists("dangling")))
    #assert(require(exists("dangling", followSymlinks: false)))
    #assert(match require(stat("dangling", followSymlinks: false)) { Some(info) => info.kind == FileKind.Symlink, None => false })
}
''')


if __name__ == '__main__':
    unittest.main()
