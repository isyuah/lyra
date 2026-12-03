import std.io.{IoError}

extern fn lyraFsDiskSpace(path: Bytes): ManagedHandle;
extern fn lyraFsDiskSpaceStatus(sample: ManagedHandle): Int;
extern fn lyraFsDiskSpaceTotal(sample: ManagedHandle): UInt;
extern fn lyraFsDiskSpaceFree(sample: ManagedHandle): UInt;
extern fn lyraFsDiskSpaceAvailable(sample: ManagedHandle): UInt;

/// Space on the mounted filesystem containing a given path, measured in bytes.
pub struct DiskSpace(
    /// The total space reported by the filesystem.
    pub val totalBytes: UInt,
    /// Free space, including blocks reserved by the filesystem.
    pub val freeBytes: UInt,
    /// Free space available to the caller, taking reservations or quotas into account when reported by the OS.
    pub val availableBytes: UInt,
) {}

/// Query the filesystem containing an existing native path. Follows symbolic links.
pub fn diskSpace(path: Path): Result<DiskSpace, IoError> {
    val sample = lyraFsDiskSpace(path.bytes())
    val status = lyraFsDiskSpaceStatus(sample)
    if status != 0 { Err(fsError("diskSpace", status)) }
    else { Ok(DiskSpace(lyraFsDiskSpaceTotal(sample), lyraFsDiskSpaceFree(sample), lyraFsDiskSpaceAvailable(sample))) }
}

/// Query the filesystem containing an existing UTF-8 path.
pub fn diskSpace(path: String): Result<DiskSpace, IoError> { diskSpace(Path.fromText(path)?) }
