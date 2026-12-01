import std.io.{IoError, IoErrorKind}

extern fn lyraFsListDirBytes(path: Bytes): ManagedHandle;
extern fn lyraFsDirNameBytes(directory: ManagedHandle, index: Int): Bytes;
extern fn lyraFsMkdtemp(parent: Bytes, prefix: String): ManagedHandle;
extern fn lyraFsMkdir(path: Bytes): Int;
extern fn lyraFsRemoveFileBytes(path: Bytes): Int;
extern fn lyraFsRemoveDirBytes(path: Bytes): Int;

/// List the direct child names as native paths, in host enumeration order.
pub fn listDir(path: Path): Result<List<Path>, IoError> {
    val directory = lyraFsListDirBytes(path.bytes())
    val status = lyraFsDirStatus(directory)
    if status != 0 { return Err(fsError("listDir", status)) }
    val entries: List<Path> = []
    for index in 0..<lyraFsDirCount(directory) {
        entries.add(Path.fromBytes(lyraFsDirNameBytes(directory, index))?)
    }
    Ok(entries)
}

/// Delete an entry at a native path, including a symbolic link itself.
pub fn removeFile(path: Path): Result<Unit, IoError> { filesystemChange("removeFile", lyraFsRemoveFileBytes(path.bytes())) }

/// Delete an empty directory at a native path.
pub fn removeDir(path: Path): Result<Unit, IoError> { filesystemChange("removeDir", lyraFsRemoveDirBytes(path.bytes())) }

/// Make an exclusive temporary directory and return its actual path.
pub fn createTempDir(parent: Path, prefix: String = "lyra-"): Result<Path, IoError> {
    val result = lyraFsMkdtemp(parent.bytes(), prefix)
    val status = lyraIoBytesStatus(result)
    if status != 0 { Err(fsError("createTempDir", status)) } else { Path.fromBytes(lyraIoBytesValue(result)) }
}

/// Create one directory, reporting an error when an entry already occupies the name.
pub fn mkdir(path: Path): Result<Unit, IoError> { filesystemChange("mkdir", lyraFsMkdir(path.bytes())) }

/// Choose whether `walk` descends into the directory seen by this callback.
pub enum WalkAction {
    /// Visit entries inside this directory.
    Descend,
    /// Skip this entry's children and continue through siblings.
    Skip,
    /// Stop the traversal successfully.
    Stop,
}

/// Walk a tree in depth-first order. Report each link as an entry without following its target.
pub fn walk(root: Path, visit: (Path, FileInfo) -> Result<WalkAction, IoError>): Result<Unit, IoError> {
    val pending: List<Path> = [root]
    while pending.size != 0 {
        val path = pending.removeAt(pending.size - 1)
        val info = (stat(path, followSymlinks: false)?).toResult { IoError(IoErrorKind.NotFound, "walk") }?
        match visit(path, info)? {
            Stop => { break },
            Skip => {},
            Descend => {
                if info.kind == FileKind.Directory {
                    val entries = listDir(path)?
                    for index in 0..<entries.size { pending.add(path.join(entries[entries.size - 1 - index])) }
                }
            },
        }
    }
    Ok({})
}
