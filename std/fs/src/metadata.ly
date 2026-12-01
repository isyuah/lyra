import std.io.{IoError, IoErrorKind}
import std.time.{Instant}

extern fn lyraFsReadlink(path: Bytes): ManagedHandle;
extern fn lyraFsSymlink(target: Bytes, path: Bytes, directory: Bool): Int;
extern fn lyraFsLink(existing: Bytes, path: Bytes): Int;
extern fn lyraFsChmod(path: Bytes, mode: UInt, follow: Bool): Int;
extern fn lyraFsChown(path: Bytes, uid: Int, gid: Int, follow: Bool): Int;
extern fn lyraFsUtimes(path: Bytes, accessSec: Int, accessNs: Int, modifySec: Int, modifyNs: Int, follow: Bool): Int;
extern fn lyraFsSetWindowsAttributes(path: Bytes, attributes: UInt, follow: Bool): Int;
extern fn lyraIoBytesStatus(result: ManagedHandle): Int;
extern fn lyraIoBytesValue(result: ManagedHandle): Bytes;

/// The target category used when creating a Windows symbolic link.
pub enum SymlinkKind {
    /// A link to a file, including a target that does not exist yet.
    File,
    /// A link to a directory, including a target that does not exist yet.
    Directory,
}

/// Read the stored target without resolving it. A dangling symlink is readable.
pub fn readlink(path: Path): Result<Path, IoError> {
    val result = lyraFsReadlink(path.bytes())
    val status = lyraIoBytesStatus(result)
    if status != 0 { Err(fsError("readlink", status)) } else { Path.fromBytes(lyraIoBytesValue(result)) }
}

/// Read the symlink target as UTF-8. Use the `Path` overload for native bytes.
pub fn readlink(path: String): Result<String, IoError> {
    val target = readlink(Path.fromText(path)?)?
    target.text().toResult { IoError(IoErrorKind.InvalidUtf8, "readlink") }
}

/// Create a symbolic link. A relative target is interpreted from the link's directory.
pub fn symlink(target: Path, path: Path, kind: SymlinkKind = SymlinkKind.File): Result<Unit, IoError> {
    filesystemChange("symlink", lyraFsSymlink(target.bytes(), path.bytes(), kind == SymlinkKind.Directory))
}

/// Create a symbolic link from UTF-8 paths, with an explicit target kind on Windows.
pub fn symlink(target: String, path: String, kind: SymlinkKind = SymlinkKind.File): Result<Unit, IoError> {
    symlink(Path.fromText(target)?, Path.fromText(path)?, kind)
}

/// Create an additional name for an existing file in the same filesystem.
pub fn link(existing: Path, path: Path): Result<Unit, IoError> {
    filesystemChange("link", lyraFsLink(existing.bytes(), path.bytes()))
}

/// Create a hard link using UTF-8 paths.
pub fn link(existing: String, path: String): Result<Unit, IoError> {
    link(Path.fromText(existing)?, Path.fromText(path)?)
}

/// Replace POSIX permission and special bits. The host may reject changing a symlink itself.
pub fn chmod(path: Path, mode: UInt, followSymlinks: Bool = true): Result<Unit, IoError> {
    filesystemChange("chmod", lyraFsChmod(path.bytes(), mode, followSymlinks))
}

/// Replace POSIX permission and special bits on a UTF-8 path.
pub fn chmod(path: String, mode: UInt, followSymlinks: Bool = true): Result<Unit, IoError> {
    chmod(Path.fromText(path)?, mode, followSymlinks)
}

fn ownership(id: UInt?): Result<Int, IoError> {
    match id {
        None => Ok(-1),
        Some(value) => if value >= 4294967295 { Err(IoError(IoErrorKind.Invalid, "chown")) } else { Ok(value.toIntChecked().unwrap()) },
    }
}

/// Change POSIX ownership. Omit an ID to keep the corresponding owner or group.
pub fn chown(path: Path, uid: UInt? = None, gid: UInt? = None, followSymlinks: Bool = true): Result<Unit, IoError> {
    filesystemChange("chown", lyraFsChown(path.bytes(), ownership(uid)?, ownership(gid)?, followSymlinks))
}

/// Change POSIX ownership on a UTF-8 path.
pub fn chown(path: String, uid: UInt? = None, gid: UInt? = None, followSymlinks: Bool = true): Result<Unit, IoError> {
    chown(Path.fromText(path)?, uid, gid, followSymlinks)
}

/// Set access and modification times, leaving omitted timestamps unchanged.
/// The host filesystem determines the precision of the observed result.
pub fn utimes(path: Path, accessed: Instant? = None, modified: Instant? = None, followSymlinks: Bool = true): Result<Unit, IoError> {
    val accessSec = match accessed { Some(when) => when.unixSeconds, None => 0 }
    val accessNs = match accessed { Some(when) => when.nanosecond, None => -1 }
    val modifySec = match modified { Some(when) => when.unixSeconds, None => 0 }
    val modifyNs = match modified { Some(when) => when.nanosecond, None => -1 }
    filesystemChange("utimes", lyraFsUtimes(path.bytes(), accessSec, accessNs, modifySec, modifyNs, followSymlinks))
}

/// Set access and modification times on a UTF-8 path.
pub fn utimes(path: String, accessed: Instant? = None, modified: Instant? = None, followSymlinks: Bool = true): Result<Unit, IoError> {
    utimes(Path.fromText(path)?, accessed, modified, followSymlinks)
}

/// Restore the settable Windows attributes of a path. Other attribute bits describe the filesystem entry.
pub fn setWindowsAttributes(path: Path, attributes: WindowsFileAttributes, followSymlinks: Bool = true): Result<Unit, IoError> {
    filesystemChange("setWindowsAttributes", lyraFsSetWindowsAttributes(path.bytes(), attributes.bits, followSymlinks))
}
