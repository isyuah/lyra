import std.collections.{HashMap, stringMap}
import std.io.{File, IoError, IoErrorKind, MemoryReader, MutableByteView, ReadResult, TransferFailure, readAll}
import std.sync.{Mutex, withLock}
import std.text.{StringOps}
import std.time.{Instant}

extern fn lyraFsRelativePathValid(path: String, allowRoot: Bool): Bool;
extern fn lyraFsListDirRooted(root: Bytes, path: String): ManagedHandle;
extern fn lyraFsDirEntryKind(directory: ManagedHandle, index: Int): Int;
extern fn lyraFsStatRooted(root: Bytes, path: String): ManagedHandle;

/// A borrowed read stream with a lifetime owned by the caller of `openRead`.
pub trait ReadFile {
    /// Read bytes into the provided range, preserving partial progress.
    fn readInto(destination: MutableByteView): ReadResult
    /// Release the open entry and its resources.
    fn close(): Unit
}

/// A read-only filesystem with relative UTF-8 paths, using `/` as the separator.
pub trait FileSystem {
    /// Open an independent reader. The caller closes the reader when done.
    fn openRead(path: String): Result<dyn ReadFile, IoError>
}

/// One direct child of a directory. Its name is stored without decoding or changing original bytes.
pub struct DirectoryEntry(
    /// Native basename bytes as returned by the filesystem.
    pub val name: Bytes,
    /// Entry kind if the directory enumeration supplies it.
    pub val kind: FileKind? = None,
) {
    /// Decode the single child name as UTF-8 when possible.
    pub fn text(): String? { name.toString() }
}

/// A sample of the metadata available from a read-only filesystem.
pub struct FileMetadata(
    /// Kind of the entry itself, including a symbolic link.
    pub val kind: FileKind,
    /// Size in bytes if available. A directory size is host-defined.
    pub val size: Int? = None,
    /// Last content modification time if supplied by the filesystem.
    pub val modifiedAt: Instant? = None,
    /// Last data access time if supplied by the filesystem.
    pub val accessedAt: Instant? = None,
    /// Last metadata change time if supplied by the filesystem.
    pub val changedAt: Instant? = None,
    /// File creation time if supplied by the filesystem.
    pub val createdAt: Instant? = None,
    /// File identifier within its device or volume, if available.
    pub val identity: FileIdentity? = None,
    /// Number of directory entries hard-linked to this file, if available.
    pub val hardLinkCount: UInt? = None,
    /// POSIX permission and special bits, where available.
    pub val mode: UInt? = None,
    /// Numeric POSIX user ID of the owner, where available.
    pub val uid: UInt? = None,
    /// Numeric POSIX group ID of the owner, where available.
    pub val gid: UInt? = None,
    /// Native Windows file attributes, where available.
    pub val windows: WindowsFileAttributes? = None,
) {}

/// Optional read-only filesystem capability for enumerating direct children.
pub trait ReadDirFileSystem {
    /// Accept `.` for the root. Entry order is unspecified and dot entries are omitted.
    fn readDir(path: String): Result<FrozenList<DirectoryEntry>, IoError>
}

/// Optional read-only filesystem capability for inspecting entry metadata.
pub trait StatFileSystem {
    /// Inspect the entry itself, including a symbolic link. A missing entry returns `None`.
    fn stat(path: String): Result<FileMetadata?, IoError>
}

/// Check the shared relative path syntax. Only a standalone `.` can identify the root.
pub fn validateFileSystemPath(path: String, allowRoot: Bool = false): Result<Unit, IoError> {
    if lyraFsRelativePathValid(path, allowRoot) { Ok({}) }
    else { Err(IoError(IoErrorKind.Invalid, "filesystem relative path")) }
}

fn dirEntryKind(kind: Int): FileKind? {
    match kind {
        0 => None,
        1 => Some(FileKind.Regular),
        2 => Some(FileKind.Directory),
        3 => Some(FileKind.Symlink),
        _ => Some(FileKind.Other),
    }
}

fn fileMetadata(info: FileInfo): FileMetadata {
    FileMetadata(info.kind, Some(info.size), Instant.fromUnix(info.modifiedUnixSeconds, info.modifiedNanosecond).toOption(),
        info.accessedAt, info.changedAt, info.createdAt, info.identity, info.hardLinkCount,
        info.posix.map { it.mode }, info.posix.map { it.uid }, info.posix.map { it.gid }, info.windows)
}

/// A view into a host directory. Opens walk only ordinary directories under the root.
pub class DirectoryFileSystem(
    /// Root directory on the host filesystem.
    pub val root: Path,
) {
    /// Open an existing regular file under the root without following links.
    pub fn openRead(path: String): Result<dyn ReadFile, IoError> { Ok(File.openWithin(root.bytes(), path)? as dyn ReadFile) }

    /// Enumerate a directory through its anchored handle. Links themselves are listed as entries.
    pub fn readDir(path: String): Result<FrozenList<DirectoryEntry>, IoError> {
        val directory = lyraFsListDirRooted(root.bytes(), path)
        val status = lyraFsDirStatus(directory)
        if status != 0 { return Err(fsError("directory filesystem readDir", status)) }
        val entries: List<DirectoryEntry> = []
        for index in 0..<lyraFsDirCount(directory) {
            entries.add(DirectoryEntry(lyraFsDirNameBytes(directory, index), dirEntryKind(lyraFsDirEntryKind(directory, index))))
        }
        Ok(FrozenList(entries))
    }

    /// Inspect an entry without following a final or intermediate symbolic link.
    pub fn stat(path: String): Result<FileMetadata?, IoError> {
        val info = infoResult(lyraFsStatRooted(root.bytes(), path), "directory filesystem stat")?
        Ok(info.map { fileMetadata(it) })
    }
}

/// Create a new regular file beneath `root`. Existing entries and symbolic links are rejected.
pub fn createInRoot(root: Path, path: String): Result<File, IoError> { File.openWithin(root.bytes(), path, create: true) }

class MemoryFile(val stream: MemoryReader) {
    val mutex: Mutex = Mutex()
    var closed: Bool = false
    fn readInto(destination: MutableByteView): ReadResult {
        withLock(mutex) {
            if closed { ReadResult.Failed(0, Error(IoError(IoErrorKind.Closed, "MemoryFile.readInto"))) }
            else { stream.readInto(destination) }
        }
    }
    fn close(): Unit { withLock(mutex) { closed = true } }
}

enum MemoryEntry {
    Regular(Bytes),
    Directory(MemoryDirectory),
}

class MemoryDirectory {
    val entries: HashMap<String, MemoryEntry> = stringMap<MemoryEntry>()
    init() {}

    fn childDirectory(name: String): Result<MemoryDirectory, IoError> {
        match entries.get(name) {
            Some(Directory(entry)) => Ok(entry),
            Some(Regular(_)) => Err(IoError(IoErrorKind.Invalid, "memory filesystem directory")),
            None => {
                val entry = MemoryDirectory()
                val _ = entries.put(name, MemoryEntry.Directory(entry))
                Ok(entry)
            },
        }
    }
}

/// An in-memory test or asset filesystem backed by immutable entries.
pub class MemoryFileSystem {
    val root: MemoryDirectory = MemoryDirectory()
    val mutex: Mutex = Mutex()

    /// Start with an empty set of files.
    pub init() {}

    /// Add or replace one file. Existing open readers retain their earlier bytes.
    pub fn put(path: String, content: Bytes): Result<Unit, IoError> {
        validateFileSystemPath(path)?
        val components = path.split("/")
        withLock(mutex) {
            var directory = root
            for index in 0..<components.size - 1 { directory = directory.childDirectory(components[index])? }
            val name = components[components.size - 1]
            if let Some(Directory(_)) = directory.entries.get(name) { return Err(IoError(IoErrorKind.Invalid, "memory filesystem put")) }
            val _ = directory.entries.put(name, MemoryEntry.Regular(content))
            Ok({})
        }
    }

    /// Make an empty directory or create its missing parents.
    pub fn putDirectory(path: String): Result<Unit, IoError> {
        validateFileSystemPath(path, allowRoot: true)?
        if path == "." { return Ok({}) }
        withLock(mutex) {
            var directory = root
            for name in path.split("/") { directory = directory.childDirectory(name)? }
            Ok({})
        }
    }

    fn lookup(path: String): MemoryEntry? {
        var selected = MemoryEntry.Directory(root)
        if path == "." { return Some(selected) }
        for name in path.split("/") {
            val next = match selected {
                Directory(directory) => directory.entries.get(name),
                Regular(_) => { return None },
            }
            selected = match next { Some(entry) => entry, None => { return None } }
        }
        Some(selected)
    }

    /// Open an independent reader of the file's current contents.
    pub fn openRead(path: String): Result<dyn ReadFile, IoError> {
        validateFileSystemPath(path)?
        val entry = withLock(mutex) { lookup(path) }
        match entry {
            Some(Regular(content)) => Ok(MemoryFile(MemoryReader(content)) as dyn ReadFile),
            Some(Directory(_)) => Err(IoError(IoErrorKind.Invalid, "memory filesystem openRead")),
            None => Err(IoError(IoErrorKind.NotFound, "memory filesystem openRead")),
        }
    }

    /// List the direct children of a stored or inferred directory.
    pub fn readDir(path: String): Result<FrozenList<DirectoryEntry>, IoError> {
        validateFileSystemPath(path, allowRoot: true)?
        withLock(mutex) {
            val entry = lookup(path).toResult { IoError(IoErrorKind.NotFound, "memory filesystem readDir") }?
            match entry {
                Regular(_) => Err(IoError(IoErrorKind.Invalid, "memory filesystem readDir")),
                Directory(directory) => {
                    val children: List<DirectoryEntry> = []
                    for child in directory.entries.entries() {
                        val kind = match child.value { Directory(_) => FileKind.Directory, Regular(_) => FileKind.Regular }
                        children.add(DirectoryEntry(child.key.toBytes(), Some(kind)))
                    }
                    Ok(FrozenList(children))
                },
            }
        }
    }

    /// Inspect the actual entry kind and the size of a stored file.
    pub fn stat(path: String): Result<FileMetadata?, IoError> {
        validateFileSystemPath(path, allowRoot: true)?
        val entry = withLock(mutex) { lookup(path) }
        Ok(match entry {
            Some(Regular(content)) => Some(FileMetadata(FileKind.Regular, Some(content.size))),
            Some(Directory(_)) => Some(FileMetadata(FileKind.Directory)),
            None => None,
        })
    }
}

/// Open, collect and close one entry, subject to the supplied whole-file byte budget.
pub fn readFrom(system: dyn FileSystem, path: String, maxBytes: Int): Result<Bytes, TransferFailure> {
    val input = match system.openRead(path) {
        Ok(file) => file,
        Err(error) => { return Err(TransferFailure(0, Error(error))) },
    }
    defer input.close()
    readAll(input, maxBytes)
}
