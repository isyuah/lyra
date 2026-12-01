import std.collections.{HashMap, stringMap, stringSet}
import std.fs.{DirectoryEntry, FileKind, FileMetadata, Path, ReadFile, SymlinkKind, chmod, chown, createInRoot, createTempDir, link, mkdir, removeDir, removeFile, rename, stat, symlink, utimes, validateFileSystemPath}
import std.io.{ByteBuffer, IoError, IoErrorKind, MutableByteView, ReadResult, ReaderAt, copy}
import std.os.{Platform, platform}
import std.text.{BytesOps, StringOps, simpleLowercase}

fn hardlinkTarget(entries: HashMap<String, ArchiveEntry>, resolved: HashMap<String, String>, path: String): Result<String, ArchiveError> {
    val seen = stringSet()
    val aliases: List<String> = []
    var current = path
    while true {
        if let Some(source) = resolved.get(current) { current = source; break }
        if !seen.add(current) { return Err(ArchiveError(ArchiveErrorKind.Invalid, "hard link cycle", Some(path))) }
        val entry = entries.get(current).toResult { ArchiveError(ArchiveErrorKind.Invalid, "missing hard link target", Some(path)) }?
        match entry.kind {
            Regular => { break },
            Hardlink(target) => { aliases.add(current); current = target },
            _ => { return Err(ArchiveError(ArchiveErrorKind.Invalid, "hard links must refer to regular files", Some(path))) },
        }
    }
    for alias in aliases { val _ = resolved.put(alias, current) }
    Ok(current)
}

class OpenArchiveFile(val cursor: ArchiveReader) {
    fn readInto(destination: MutableByteView): ReadResult { cursor.readInto(destination) }
    fn close(): Unit { val _ = cursor.close() }
}

struct ArchiveTree(val metadata: HashMap<String, FileMetadata>, val directories: HashMap<String, FrozenList<DirectoryEntry>>)

/// A read-only `std.fs.FileSystem` whose entry streams have independent cursors.
pub class ArchiveFileSystem<R: ReaderAt> {
    val source: R
    val length: Int
    val maxEntries: Int
    val files: HashMap<String, String>
    val tree: ArchiveTree

    init(source: R, length: Int, maxEntries: Int, files: HashMap<String, String>, tree: ArchiveTree) {
        this.source = source
        this.length = length
        this.maxEntries = maxEntries
        this.files = files
        this.tree = tree
    }

    /// Open a regular file or hard-link alias. The archive source must stay open and unchanged.
    pub fn openRead(path: String): Result<dyn ReadFile, IoError> {
        validateFileSystemPath(path)?
        val target = files.get(path).toResult {
            IoError(if tree.metadata.contains(path) { IoErrorKind.Invalid } else { IoErrorKind.NotFound }, "archive filesystem openRead")
        }?
        val reader = match ArchiveReader.open(source, length, maxEntries: maxEntries) {
            Ok(value) => value,
            Err(_) => { return Err(IoError(IoErrorKind.Invalid, "ArchiveFileSystem.openRead")) },
        }
        var borrowed = false
        defer { if !borrowed { val _ = reader.close() } }
        while true {
            match reader.next() {
                Ok(Some(entry)) => {
                    if entry.path == target && entry.kind == ArchiveKind.Regular {
                        borrowed = true
                        return Ok(OpenArchiveFile(reader) as dyn ReadFile)
                    }
                },
                Ok(None) => { return Err(IoError(IoErrorKind.NotFound, "ArchiveFileSystem.openRead")) },
                Err(error) => { return Err(IoError(IoErrorKind.Invalid, error.message())) },
            }
        }
        Err(IoError(IoErrorKind.NotFound, "ArchiveFileSystem.openRead"))
    }

    /// Enumerate direct children of an explicit or inferred archive directory.
    pub fn readDir(path: String): Result<FrozenList<DirectoryEntry>, IoError> {
        validateFileSystemPath(path, allowRoot: true)?
        tree.directories.get(path).toResult {
            IoError(if tree.metadata.contains(path) { IoErrorKind.Invalid } else { IoErrorKind.NotFound }, "archive filesystem readDir")
        }
    }

    /// Read an indexed metadata snapshot without reopening or consuming the archive.
    pub fn stat(path: String): Result<FileMetadata?, IoError> {
        validateFileSystemPath(path, allowRoot: true)?
        Ok(tree.metadata.get(path))
    }
}

fn remember(entries: HashMap<String, ArchiveEntry>, entry: ArchiveEntry): Result<Unit, ArchiveError> {
    if entries.contains(entry.path) { return Err(ArchiveError(ArchiveErrorKind.Invalid, "duplicate archive entry", Some(entry.path))) }
    val _ = entries.put(entry.path, entry)
    Ok({})
}

fn archiveMetadata(entry: ArchiveEntry, hardLinkCount: UInt? = None): FileMetadata {
    val kind = match entry.kind {
        Regular => FileKind.Regular,
        Directory => FileKind.Directory,
        Symlink(_, _) => FileKind.Symlink,
        _ => FileKind.Other,
    }
    val size = match entry.kind {
        Regular => Some(entry.size),
        Symlink(target, _) => Some(target.byteSize),
        _ => None,
    }
    FileMetadata(kind, size, entry.modified, entry.accessed, hardLinkCount: hardLinkCount, mode: entry.mode, uid: entry.uid, gid: entry.gid)
}

fn archiveTree(entries: HashMap<String, ArchiveEntry>, files: HashMap<String, String>): Result<ArchiveTree, ArchiveError> {
    val metadata = stringMap<FileMetadata>()
    val linkCounts = stringMap<UInt>()
    for item in files.entries() { val _ = linkCounts.put(item.value, (linkCounts.get(item.value) ?? 0) + 1) }
    for item in entries.entries() {
        val entry = item.value
        if item.key == "." && entry.kind != ArchiveKind.Directory {
            return Err(ArchiveError(ArchiveErrorKind.Invalid, "archive root must be a directory", Some(item.key)))
        }
        val info = if let Some(target) = files.get(item.key) { archiveMetadata(entries.get(target).unwrap(), linkCounts.get(target)) }
            else { archiveMetadata(entry) }
        val _ = metadata.put(item.key, info)
    }
    if !metadata.contains(".") { val _ = metadata.put(".", FileMetadata(FileKind.Directory)) }
    for item in entries.entries() {
        val components = item.key.split("/")
        var prefix = ""
        for index in 0..<components.size - 1 {
            prefix = if prefix == "" { components[index] } else { prefix + "/" + components[index] }
            match metadata.get(prefix) {
                None => { val _ = metadata.put(prefix, FileMetadata(FileKind.Directory)) },
                Some(info) => {
                    if info.kind != FileKind.Directory {
                        return Err(ArchiveError(ArchiveErrorKind.Invalid, "archive parent is not a directory", Some(prefix)))
                    }
                },
            }
        }
    }
    val children = stringMap<List<DirectoryEntry>>()
    for item in metadata.entries() {
        if item.value.kind == FileKind.Directory { val _ = children.put(item.key, []) }
    }
    for item in metadata.entries() {
        if item.key == "." { continue }
        val path = item.key.toBytes()
        val separator = path.lastIndexOf(b"/") ?? -1
        val parent = if separator < 0 { "." } else { path.slice(0..<separator).toString().unwrap() }
        val name = path.slice((separator + 1)..<path.size)
        children.get(parent).unwrap().add(DirectoryEntry(name, Some(item.value.kind)))
    }
    val directories = stringMap<FrozenList<DirectoryEntry>>()
    for item in children.entries() { val _ = directories.put(item.key, FrozenList(item.value)) }
    Ok(ArchiveTree(metadata, directories))
}

/// Index the headers and resolve hard links. The source is borrowed and must remain unchanged.
pub fn mountArchive<R: ReaderAt>(source: R, length: Int, maxEntries: Int = 100000): Result<ArchiveFileSystem<R>, ArchiveError> {
    val reader = ArchiveReader.open(source, length, maxEntries: maxEntries)?
    defer { val _ = reader.close() }
    val entries = stringMap<ArchiveEntry>()
    while true {
        match reader.next()? {
            Some(entry) => { remember(entries, entry)? },
            None => { break },
        }
    }
    val files = stringMap<String>()
    for item in entries.entries() {
        if item.value.kind == ArchiveKind.Regular { val _ = files.put(item.key, item.key) }
        if let Hardlink(_) = item.value.kind { val _ = hardlinkTarget(entries, files, item.key)? }
    }
    Ok(ArchiveFileSystem<R>(source, length, maxEntries, files, archiveTree(entries, files)?))
}

/// Extraction publishes a fresh destination directory. `maxBytes` counts logical bytes in regular entries.
pub struct ArchiveExtractOptions(
    /// Limit on logical bytes extracted from regular entries. Hard-link aliases add no bytes.
    pub val maxBytes: Int = 268435456,
    /// Apply access and modification times that the archive records.
    pub val restoreTimes: Bool = true,
    /// Apply POSIX permission modes to regular entries and directories on Linux.
    pub val restorePermissions: Bool = true,
    /// Apply recorded numeric user and group ownership when the host permits it.
    pub val restoreOwner: Bool = false,
    /// Include set-user-ID, set-group-ID, and sticky bits when restoring permissions.
    pub val restoreSpecialModeBits: Bool = false,
) {}

/// Counts from an extraction that published its complete destination directory.
pub struct ArchiveExtracted(
    /// Number of headers processed, including directories and link entries.
    pub val entries: Int,
    /// Logical bytes copied from regular entries.
    pub val bytes: Int,
) {}

fn restoreResult<T>(result: Result<T, IoError>, path: String): Result<T, ArchiveError> {
    match result {
        Ok(value) => Ok(value),
        Err(error) => Err(ArchiveError(ArchiveErrorKind.Restore, "filesystem operation failed", Some(path), Some(Error(error)))),
    }
}

fn childPath(root: Path, path: String): Path { if path == "." { root } else { root.join(Path.fromText(path).unwrap()) } }

fn windowsPart(part: String): Bool {
    if part.endsWith(".") || part.endsWith(" ") { return false }
    for byte in part.toBytes() {
        if byte < 32 || byte == 34 || byte == 42 || byte == 60 || byte == 62 || byte == 63 || byte == 124 { return false }
    }
    val name = simpleLowercase(part.split(".")[0]).trim()
    match name {
        "con" | "prn" | "aux" | "nul" | "conin$" | "conout$" => false,
        _ => {
            if name.size == 4 && (name.startsWith("com") || name.startsWith("lpt")) {
                val suffix = name.substring(3)
                for digit in ["1", "2", "3", "4", "5", "6", "7", "8", "9", "¹", "²", "³"] { if digit == suffix { return false } }
            }
            true
        },
    }
}

fn symlinkDestination(path: String, target: String, windows: Bool): Result<String, ArchiveError> {
    val invalid = ArchiveError(ArchiveErrorKind.Invalid, "symbolic link target escapes the destination or has an invalid component", Some(path))
    if target == "" || target.startsWith("/") { return Err(invalid) }
    val parts = path.split("/")
    val resolved = parts.slice(0..<parts.size - 1)
    var descended = false
    for part in target.split("/") {
        if part == "" || part == "." { continue }
        if part == ".." {
            // Parent components precede names so later traversal through a link cannot change their meaning.
            if descended || resolved.size == 0 { return Err(invalid) }
            val _ = resolved.removeAt(resolved.size - 1)
        } else {
            if !pathComponent(part) || (windows && !windowsPart(part)) { return Err(invalid) }
            resolved.add(part)
            descended = true
        }
    }
    var result = ""
    for part in resolved { result = if result == "" { part } else { result + "/" + part } }
    Ok(if result == "" { "." } else { result })
}

struct StageEntry(val path: Path, val name: String, val directory: Bool)

class Extraction(val root: Path, val options: ArchiveExtractOptions, val windows: Bool) {
    val headers: HashMap<String, ArchiveEntry> = stringMap<ArchiveEntry>()
    val types: HashMap<String, ArchiveKind> = stringMap<ArchiveKind>()
    val entries: List<ArchiveEntry> = []
    val created: List<StageEntry> = []
    val scratch: ByteBuffer = ByteBuffer(65536)
    var total: Int = 0

    fn makeDirectory(name: String): Result<Unit, ArchiveError> {
        if let Some(kind) = types.get(name) {
            if kind == ArchiveKind.Directory { return Ok({}) }
            return Err(ArchiveError(ArchiveErrorKind.Invalid, "parent is not a directory", Some(name)))
        }
        val path = childPath(root, name)
        restoreResult(mkdir(path), name)?
        created.add(StageEntry(path, name, true))
        val _ = types.put(name, ArchiveKind.Directory)
        Ok({})
    }

    fn writeData(reader: ArchiveReader, entry: ArchiveEntry): Result<Unit, ArchiveError> {
        if entry.size > options.maxBytes - total { return Err(ArchiveError(ArchiveErrorKind.Limit, "extracted data exceeds byte limit", Some(entry.path))) }
        val file = restoreResult(createInRoot(root, entry.path), entry.path)?
        defer file.close()
        created.add(StageEntry(childPath(root, entry.path), entry.path, false))
        val count = match copy(reader, file, scratch) {
            Ok(count) => count,
            Err(error) => { return Err(ArchiveError(ArchiveErrorKind.Read, "could not extract file data", Some(entry.path), Some(Error(error)))) },
        }
        if count != entry.size { return Err(ArchiveError(ArchiveErrorKind.Malformed, "entry size differs from header", Some(entry.path))) }
        restoreResult(file.flush(), entry.path)?
        total += count
        Ok({})
    }

    fn accept(reader: ArchiveReader, entry: ArchiveEntry): Result<Unit, ArchiveError> {
        val name = entry.path
        remember(headers, entry)?
        entries.add(entry)
        if name == "." {
            if entry.kind == ArchiveKind.Directory { return Ok({}) }
            return Err(ArchiveError(ArchiveErrorKind.Invalid, "archive root must be a directory", Some(name)))
        }
        val parts = name.split("/")
        if windows {
            for part in parts {
                if !windowsPart(part) { return Err(ArchiveError(ArchiveErrorKind.Invalid, "invalid Windows path component", Some(name))) }
            }
        }
        var parent = ""
        for index in 0..<parts.size - 1 {
            parent = if parent == "" { parts[index] } else { parent + "/" + parts[index] }
            makeDirectory(parent)?
        }
        if entry.kind == ArchiveKind.Directory { return makeDirectory(name) }
        if types.contains(name) { return Err(ArchiveError(ArchiveErrorKind.Invalid, "entry conflicts with a directory", Some(name))) }
        val _ = types.put(name, entry.kind)
        match entry.kind {
            Regular => writeData(reader, entry),
            Other => Err(ArchiveError(ArchiveErrorKind.Unsupported, "archive entry type cannot be extracted", Some(name))),
            _ => Ok({}),
        }
    }

    fn materializeLinks(): Result<Unit, ArchiveError> {
        val resolved = stringMap<String>()
        for entry in entries {
            if let Hardlink(_) = entry.kind {
                val original = hardlinkTarget(headers, resolved, entry.path)?
                val path = childPath(root, entry.path)
                restoreResult(link(childPath(root, original), path), entry.path)?
                created.add(StageEntry(path, entry.path, false))
            }
        }
        for entry in entries {
            if let Symlink(target, declared) = entry.kind {
                val resolvedPath = symlinkDestination(entry.path, target, windows)?
                val knownDirectory = resolvedPath == "." || types.get(resolvedPath) == Some(ArchiveKind.Directory)
                val kind = if knownDirectory || target.endsWith("/") { SymlinkKind.Directory } else { declared }
                val path = childPath(root, entry.path)
                restoreResult(symlink(Path.fromText(target).unwrap(), path, kind), entry.path)?
                created.add(StageEntry(path, entry.path, false))
            }
        }
        Ok({})
    }

    fn restore(entry: ArchiveEntry): Result<Unit, ArchiveError> {
        if let Hardlink(_) = entry.kind { return Ok({}) }
        val path = childPath(root, entry.path)
        if options.restoreOwner && (entry.uid != None || entry.gid != None) {
            restoreResult(chown(path, entry.uid, entry.gid, followSymlinks: false), entry.path)?
        }
        if !windows && options.restorePermissions && (entry.kind == ArchiveKind.Directory || entry.kind == ArchiveKind.Regular) {
            if let Some(mode) = entry.mode {
                val permissions = if options.restoreSpecialModeBits { mode } else { mode & 511 }
                restoreResult(chmod(path, permissions, followSymlinks: false), entry.path)?
            }
        }
        if options.restoreTimes && (entry.modified != None || entry.accessed != None) {
            restoreResult(utimes(path, entry.accessed, entry.modified, followSymlinks: false), entry.path)?
        }
        Ok({})
    }

    fn populate(source: ArchiveReader): Result<Unit, ArchiveError> {
        while true {
            match source.next()? {
                Some(entry) => { accept(source, entry)? },
                None => { break },
            }
        }
        materializeLinks()?
        for entry in entries { if entry.kind != ArchiveKind.Directory { restore(entry)? } }
        // Created directories are parent-first. Apply directory metadata after their children.
        for index in 0..<created.size {
            val node = created[created.size - 1 - index]
            if node.directory { if let Some(entry) = headers.get(node.name) { restore(entry)? } }
        }
        if let Some(entry) = headers.get(".") { restore(entry)? }
        Ok({})
    }

    fn cleanup(): Result<Unit, ArchiveError> {
        if !windows {
            val _ = chmod(root, 448, followSymlinks: false)
            for entry in created { if entry.directory { val _ = chmod(entry.path, 448, followSymlinks: false) } }
        }
        var firstFailure: Error? = None
        for index in 0..<created.size {
            val entry = created[created.size - 1 - index]
            val removed = if entry.directory { removeDir(entry.path) } else { removeFile(entry.path) }
            if let Err(error) = removed {
                if firstFailure == None {
                    val cause = Some(Error(error))
                    firstFailure = Some(Error(ArchiveError(ArchiveErrorKind.Restore, "could not remove staging entry",
                        entry.path.text(), cause), cause: cause))
                }
            }
        }
        if let Err(error) = removeDir(root) {
            if let Ok(None) = stat(root, followSymlinks: false) { return Ok({}) }
            val cause = Error(error)
            val detail = if let Some(earlier) = firstFailure { cause.withSuppressed(earlier) } else { cause }
            return Err(ArchiveError(ArchiveErrorKind.Restore, "could not remove staging directory", root.text(), Some(detail)))
        }
        Ok({})
    }
}

/// Extract into an exclusive staging directory and publish it only after payload and metadata restoration succeed.
/// The destination must be absent and its parent must exist. Symbolic links are created after all files and directories.
pub fn extractArchive(source: ArchiveReader, destination: String, options: ArchiveExtractOptions = ArchiveExtractOptions()): Result<ArchiveExtracted, ArchiveError> {
    val path = restoreResult(Path.fromText(destination), destination)?
    val leaf = path.name().toResult { ArchiveError(ArchiveErrorKind.Invalid, "destination has no filename", Some(destination)) }?
    if options.maxBytes < 0 || leaf == b"." || leaf == b".." {
        return Err(ArchiveError(ArchiveErrorKind.Invalid, "invalid destination or byte limit", Some(destination)))
    }
    if restoreResult(stat(path, followSymlinks: false), destination)? != None {
        return Err(ArchiveError(ArchiveErrorKind.Restore, "destination already exists", Some(destination)))
    }
    val parent = path.parent() ?? Path.fromText(".").unwrap()
    val root = restoreResult(createTempDir(parent, prefix: ".lyra-archive-"), destination)?
    val stage = Extraction(root, options, platform() == Platform.Windows)
    var cleanupOnUnwind = true
    defer {
        if cleanupOnUnwind {
            if let Err(error) = stage.cleanup() { throw Exception(error.message()) }
        }
    }
    val outcome = stage.populate(source).flatMap { restoreResult(rename(root.text().unwrap(), destination), destination) }
    cleanupOnUnwind = false
    if let Err(primary) = outcome {
        if let Err(cleanup) = stage.cleanup() {
            val cause = Error(primary, cause: primary.cause).withSuppressed(Error(cleanup, cause: cleanup.cause))
            return Err(ArchiveError(ArchiveErrorKind.Restore, "extraction failed and staging remains", cleanup.path, Some(cause)))
        }
        return Err(primary)
    }
    Ok(ArchiveExtracted(stage.entries.size, stage.total))
}
