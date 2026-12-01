import std.io.{File, IoError, IoErrorKind}
import std.os.{platform, Platform}
import std.time.{Instant}
pub import std.io.{NativeTempFile, TempFile, createTempFile}

extern fn lyraFsPathJoin(base: String, segment: String): String;
extern fn lyraFsListDir(path: String): ManagedHandle;
extern fn lyraFsDirStatus(directory: ManagedHandle): Int;
extern fn lyraFsDirCount(directory: ManagedHandle): Int;
extern fn lyraFsDirName(directory: ManagedHandle, index: Int): String;
extern fn lyraFsMkdirAll(path: Bytes): Int;
extern fn lyraFsRemoveFile(path: String): Int;
extern fn lyraFsAtomicWrite(path: Bytes, content: Bytes): Int;
extern fn lyraFsStat(path: Bytes, follow: Bool): ManagedHandle;
extern fn lyraFsFileStat(file: ManagedHandle): ManagedHandle;
extern fn lyraFsInfoStatus(info: ManagedHandle): Int;
extern fn lyraFsInfoKind(info: ManagedHandle): Int;
extern fn lyraFsInfoSize(info: ManagedHandle): Int;
extern fn lyraFsInfoModifiedSeconds(info: ManagedHandle): Int;
extern fn lyraFsInfoModifiedNanosecond(info: ManagedHandle): Int;
extern fn lyraFsInfoAccessedSeconds(info: ManagedHandle): Int;
extern fn lyraFsInfoAccessedNanosecond(info: ManagedHandle): Int;
extern fn lyraFsInfoChangedSeconds(info: ManagedHandle): Int;
extern fn lyraFsInfoChangedNanosecond(info: ManagedHandle): Int;
extern fn lyraFsInfoHasCreation(info: ManagedHandle): Bool;
extern fn lyraFsInfoCreatedSeconds(info: ManagedHandle): Int;
extern fn lyraFsInfoCreatedNanosecond(info: ManagedHandle): Int;
extern fn lyraFsInfoDevice(info: ManagedHandle): UInt;
extern fn lyraFsInfoFile(info: ManagedHandle): UInt;
extern fn lyraFsInfoLinks(info: ManagedHandle): UInt;
extern fn lyraFsInfoMode(info: ManagedHandle): UInt;
extern fn lyraFsInfoUid(info: ManagedHandle): UInt;
extern fn lyraFsInfoGid(info: ManagedHandle): UInt;
extern fn lyraFsInfoWindowsAttributes(info: ManagedHandle): Int;
extern fn lyraFsRename(from: Bytes, to: Bytes, replace: Bool): Int;
extern fn lyraFsCopy(from: Bytes, to: Bytes, replace: Bool): Int;
extern fn lyraFsRemoveDir(path: String): Int;
extern fn lyraFsCwd(): ManagedHandle;

/// `stat` 取样路径时识别的文件系统条目种类。
pub enum FileKind {
    /// 普通文件。
    Regular,
    /// 目录。
    Directory,
    /// 符号链接本身，通过 `followSymlinks: false` 查询。
    Symlink,
    /// 其他条目，例如管道或设备。
    Other,
}

/// Device or volume and file number in a single mounted filesystem.
pub struct FileIdentity(
    /// Host device or volume identifier.
    pub val device: UInt,
    /// Host file number, shared by hard links.
    pub val file: UInt,
)

/// POSIX permission bits and numeric ownership.
pub struct PosixMetadata(
    /// Permission and special bits, with file kind kept separately.
    pub val mode: UInt,
    /// Numeric owning user ID.
    pub val uid: UInt,
    /// Numeric owning group ID.
    pub val gid: UInt,
)

/// Native Windows file attributes, distinct from POSIX permissions.
pub struct WindowsFileAttributes(
    /// The Win32 `FILE_ATTRIBUTE_*` bit field.
    pub val bits: UInt,
) {
    /// Whether the file has the Windows read-only attribute.
    pub val readOnly: Bool get() { (bits & 1) != 0 }
    /// Whether the file has the Windows hidden attribute.
    pub val hidden: Bool get() { (bits & 2) != 0 }
}

/// 单次 `stat` 读取的元数据快照，不会随之后的文件变化更新。
pub struct FileInfo(
    /// 被查询条目的种类。
    pub val kind: FileKind,
    /// 宿主报告的字节大小；对目录不是子项大小之和。
    pub val size: Int,
    /// 最近修改时间的 Unix 整秒部分。
    pub val modifiedUnixSeconds: Int,
    /// 最近修改时间的秒内纳秒部分，精度取决于文件系统。
    pub val modifiedNanosecond: Int,
    /// Last access time when supplied by the filesystem.
    pub val accessedAt: Instant? = None,
    /// Last metadata change time when supplied by the filesystem.
    pub val changedAt: Instant? = None,
    /// Creation time, if the native filesystem provides it.
    pub val createdAt: Instant? = None,
    /// Filesystem identity, if available for this entry.
    pub val identity: FileIdentity? = None,
    /// Number of hard links when supplied by the filesystem.
    pub val hardLinkCount: UInt? = None,
    /// POSIX metadata on systems with numeric ownership.
    pub val posix: PosixMetadata? = None,
    /// Win32 attributes on Windows when the filesystem provides them.
    pub val windows: WindowsFileAttributes? = None,
) {
    /// Last content modification time as a UTC timeline value.
    pub val modifiedAt: Instant get() { Instant.fromUnix(modifiedUnixSeconds, modifiedNanosecond).unwrap() }
}

fn fsError(operation: String, status: Int): IoError {
    val kind = match status {
        -2 => IoErrorKind.Closed,
        -3 => IoErrorKind.Busy,
        -4 => IoErrorKind.Invalid,
        -5 => IoErrorKind.InvalidUtf8,
        -7 => IoErrorKind.LimitExceeded,
        -8 => IoErrorKind.Unsupported,
        -9 => IoErrorKind.PermissionDenied,
        -10 => IoErrorKind.CrossDevice,
        -11 => IoErrorKind.NotFound,
        _ => IoErrorKind.System(status),
    }
    IoError(kind, operation)
}

fn filesystemChange(operation: String, status: Int): Result<Unit, IoError> {
    if status == 0 { Ok({}) } else { Err(fsError(operation, status)) }
}

/// 用本机分隔符拼接非空片段，绝对路径重置前缀；不解析 `.`、`..` 或符号链接。
pub fn pathJoin(parts: String...): String {
    var result = ""
    for part in parts { result = lyraFsPathJoin(result, part) }
    result
}

/// 列出目录的直接子项名称，不含 `.` 和 `..`，不保证顺序；非 UTF-8 名称使整个查询失败。
pub fn listDir(path: String): Result<List<String>, IoError> {
    val directory = lyraFsListDir(path)
    val status = lyraFsDirStatus(directory)
    if status != 0 { return Err(fsError("listDir", status)) }
    val names: List<String> = []
    for index in 0..<lyraFsDirCount(directory) { names.add(lyraFsDirName(directory, index)) }
    Ok(names)
}

/// 创建目录和缺少的父目录；目标已是目录时成功，遇到同名文件时报错。
pub fn mkdirAll(path: String): Result<Unit, IoError> {
    filesystemChange("mkdirAll", lyraFsMkdirAll(path.toBytes()))
}

/// Create a native directory path and any missing parents.
pub fn mkdirAll(path: Path): Result<Unit, IoError> { filesystemChange("mkdirAll", lyraFsMkdirAll(path.bytes())) }

/// 删除单个文件路径，不遍历目录。
pub fn removeFile(path: String): Result<Unit, IoError> {
    filesystemChange("removeFile", lyraFsRemoveFile(path))
}

/// 将同目录临时文件写完后原子替换目标，读者不会看到部分内容；不复制旧元数据，也不承诺掉电持久性。
pub fn atomicWrite(path: String, content: Bytes): Result<Unit, IoError> {
    filesystemChange("atomicWrite", lyraFsAtomicWrite(path.toBytes(), content))
}

/// Replace a native path atomically after writing all bytes to a temporary file in its directory.
pub fn atomicWrite(path: Path, content: Bytes): Result<Unit, IoError> {
    filesystemChange("atomicWrite", lyraFsAtomicWrite(path.bytes(), content))
}

/// 读取路径元数据；路径不存在为 `Ok(None)`，权限等系统失败仍为 `Err`。可选择不跟随符号链接。
pub fn stat(path: String, followSymlinks: Bool = true): Result<FileInfo?, IoError> {
    stat(Path.fromText(path)?, followSymlinks)
}

/// Read a metadata snapshot for a native path, including a non-UTF-8 Linux name.
pub fn stat(path: Path, followSymlinks: Bool = true): Result<FileInfo?, IoError> {
    infoResult(lyraFsStat(path.bytes(), followSymlinks), "stat")
}

/// Read metadata from an open file handle without resolving its path again.
pub fn stat(file: File): Result<FileInfo, IoError> {
    val info = infoResult(lyraFsFileStat(file.nativeHandle()), "fstat")?
    Ok(info.unwrap())
}

fn infoResult(info: ManagedHandle, operation: String): Result<FileInfo?, IoError> {
    val status = lyraFsInfoStatus(info)
    if status != 0 { return Err(fsError(operation, status)) }
    val kind = match lyraFsInfoKind(info) {
        0 => return Ok(None),
        1 => FileKind.Regular,
        2 => FileKind.Directory,
        3 => FileKind.Symlink,
        _ => FileKind.Other,
    }
    val accessed = Instant.fromUnix(lyraFsInfoAccessedSeconds(info), lyraFsInfoAccessedNanosecond(info)).toOption()
    val changed = Instant.fromUnix(lyraFsInfoChangedSeconds(info), lyraFsInfoChangedNanosecond(info)).toOption()
    val created = if lyraFsInfoHasCreation(info) {
        Instant.fromUnix(lyraFsInfoCreatedSeconds(info), lyraFsInfoCreatedNanosecond(info)).toOption()
    } else { None }
    val id = lyraFsInfoFile(info)
    val linkCount = lyraFsInfoLinks(info)
    val windows = lyraFsInfoWindowsAttributes(info)
    val posix = if platform() == Platform.Linux { Some(PosixMetadata(lyraFsInfoMode(info), lyraFsInfoUid(info), lyraFsInfoGid(info))) } else { None }
    Ok(Some(FileInfo(kind, lyraFsInfoSize(info), lyraFsInfoModifiedSeconds(info), lyraFsInfoModifiedNanosecond(info),
        accessed, changed, created, if id == 0 { None } else { Some(FileIdentity(lyraFsInfoDevice(info), id)) },
        if linkCount == 0 { None } else { Some(linkCount) }, posix,
        if windows < 0 { None } else { Some(WindowsFileAttributes(windows.toUIntChecked().unwrap())) })))
}

/// 判断路径是否存在；仅缺失返回 `false`，保留 `stat` 的查询错误。
pub fn exists(path: String, followSymlinks: Bool = true): Result<Bool, IoError> {
    exists(Path.fromText(path)?, followSymlinks)
}

/// Whether an entry exists at a native path, reporting unsuccessful metadata lookups.
pub fn exists(path: Path, followSymlinks: Bool = true): Result<Bool, IoError> { Ok(stat(path, followSymlinks)? != None) }

/// 判断路径是否为目录；缺失或为其他种类返回 `false`，查询失败返回错误。
pub fn isDir(path: String, followSymlinks: Bool = true): Result<Bool, IoError> {
    isDir(Path.fromText(path)?, followSymlinks)
}

/// Whether a native path names a directory, with optional link following.
pub fn isDir(path: Path, followSymlinks: Bool = true): Result<Bool, IoError> {
    Ok(match stat(path, followSymlinks)? { Some(info) => info.kind == FileKind.Directory, None => false })
}

/// 在同一文件系统内原子重命名，默认不覆盖已有目标。
pub fn rename(from: String, to: String, replace: Bool = false): Result<Unit, IoError> {
    filesystemChange("rename", lyraFsRename(from.toBytes(), to.toBytes(), replace))
}

/// Rename a native path atomically within its filesystem, with replacement opt-in.
pub fn rename(from: Path, to: Path, replace: Bool = false): Result<Unit, IoError> {
    filesystemChange("rename", lyraFsRename(from.bytes(), to.bytes(), replace))
}

/// 复制文件内容，默认独占创建目标；覆盖不保证原子性，也不承诺复制全部元数据。
pub fn copy(from: String, to: String, replace: Bool = false): Result<Unit, IoError> {
    filesystemChange("copy", lyraFsCopy(from.toBytes(), to.toBytes(), replace))
}

/// Copy file contents between native paths. The destination is created exclusively unless replacement is requested.
pub fn copy(from: Path, to: Path, replace: Bool = false): Result<Unit, IoError> {
    filesystemChange("copy", lyraFsCopy(from.bytes(), to.bytes(), replace))
}

/// 删除空目录；非空目录会报错，不递归删除。
pub fn removeDir(path: String): Result<Unit, IoError> {
    filesystemChange("removeDir", lyraFsRemoveDir(path))
}

/// 读取进程当前工作目录，不能表示为 UTF-8 时返回错误。
pub fn cwd(): Result<String, IoError> {
    (cwdPath()?).text().toResult { IoError(IoErrorKind.InvalidUtf8, "cwd") }
}

/// Read the process working directory, preserving non-UTF-8 directory names on Linux.
pub fn cwdPath(): Result<Path, IoError> {
    val data = lyraFsCwd()
    val status = lyraIoBytesStatus(data)
    if status == 0 { Path.fromBytes(lyraIoBytesValue(data)) } else { Err(fsError("cwd", status)) }
}
