import std.io.{IoError, IoErrorKind, MemoryReader}

/// An immutable directory tree supplied by a `const` initialized with `#embed`.
pub struct EmbeddedFileSystem(val index: Bytes, val bytes: Bytes) {
    // The compiler emits little-endian words. Each directory's children are contiguous and sorted by name.
    fn entryWord(entry: Int, field: Int): Int {
        val offset = entry * 20 + field * 4
        val a: Int = index[offset]
        val b: Int = index[offset + 1]
        val c: Int = index[offset + 2]
        val d: Int = index[offset + 3]
        a | (b << 8) | (c << 16) | (d << 24)
    }

    fn isDirectory(entry: Int): Bool { entryWord(entry, 4) == 1 }

    fn compareName(path: Bytes, start: Int, end: Int, entry: Int): Int {
        val offset = entryWord(entry, 0)
        val length = entryWord(entry, 1)
        val size = end - start
        val shared = if size < length { size } else { length }
        for i in 0..<shared {
            val requested: Int = path[start + i]
            val indexed: Int = bytes[offset + i]
            if requested != indexed { return requested - indexed }
        }
        size - length
    }

    fn child(parent: Int, path: Bytes, start: Int, end: Int): Int? {
        var low = entryWord(parent, 2)
        var high = low + entryWord(parent, 3)
        while low < high {
            val middle = low + (high - low) / 2
            val order = compareName(path, start, end, middle)
            if order == 0 { return Some(middle) }
            if order < 0 { high = middle } else { low = middle + 1 }
        }
        None
    }

    fn find(path: String): Int? {
        if path == "." { return Some(0) }
        val requested = path.toBytes()
        var entry = 0
        var start = 0
        while start < requested.size {
            if !isDirectory(entry) { return None }
            var end = start
            while end < requested.size && requested[end] != 47 { end += 1 }
            if let Some(next) = child(entry, requested, start, end) { entry = next } else { return None }
            start = end + 1
        }
        Some(entry)
    }

    /// Open a regular file with an independent cursor over its embedded bytes.
    pub fn openRead(path: String): Result<dyn ReadFile, IoError> {
        validateFileSystemPath(path)?
        val entry = find(path).toResult { IoError(IoErrorKind.NotFound, "embedded filesystem openRead") }?
        if isDirectory(entry) { return Err(IoError(IoErrorKind.Invalid, "embedded filesystem openRead")) }
        val start = entryWord(entry, 2)
        Ok(MemoryFile(MemoryReader(bytes, start, start + entryWord(entry, 3))) as dyn ReadFile)
    }

    /// List the immediate children of a directory. `.` denotes the embedded root.
    pub fn readDir(path: String): Result<FrozenList<DirectoryEntry>, IoError> {
        validateFileSystemPath(path, allowRoot: true)?
        val entry = find(path).toResult { IoError(IoErrorKind.NotFound, "embedded filesystem readDir") }?
        if !isDirectory(entry) { return Err(IoError(IoErrorKind.Invalid, "embedded filesystem readDir")) }
        val first = entryWord(entry, 2)
        val entries: List<DirectoryEntry> = []
        for child in first..<first + entryWord(entry, 3) {
            val start = entryWord(child, 0)
            val name = bytes.slice(start..<start + entryWord(child, 1))
            val kind = if isDirectory(child) { FileKind.Directory } else { FileKind.Regular }
            entries.add(DirectoryEntry(name, Some(kind)))
        }
        Ok(FrozenList(entries))
    }

    /// Return the entry kind and regular-file byte length. `.` denotes the embedded root.
    pub fn stat(path: String): Result<FileMetadata?, IoError> {
        validateFileSystemPath(path, allowRoot: true)?
        Ok(find(path).map {
            val entry = it
            if isDirectory(entry) { FileMetadata(FileKind.Directory) }
            else { FileMetadata(FileKind.Regular, Some(entryWord(entry, 3))) }
        })
    }
}
