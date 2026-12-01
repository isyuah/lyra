import std.io.{ByteView, IoError, IoErrorKind, MutableByteView, ReadResult, TransferFailure}

extern fn lyraFsMapOpen(path: Bytes, offset: Int, length: Int, writable: Bool): ManagedHandle;
extern fn lyraFsMapStatus(mapping: ManagedHandle): Int;
extern fn lyraFsMapSize(mapping: ManagedHandle): Int;
extern fn lyraFsMapTransfer(mapping: ManagedHandle, offset: Int, view: ManagedHandle, writing: Bool): ManagedHandle;
extern fn lyraFsMapSync(mapping: ManagedHandle): Int;
extern fn lyraFsMapClose(mapping: ManagedHandle): Unit;
extern fn lyraIoPositionStatus(result: ManagedHandle): Int;
extern fn lyraIoPositionValue(result: ManagedHandle): Int;

fn mappingRead(mapping: ManagedHandle, offset: Int, destination: MutableByteView): ReadResult {
    val result = lyraFsMapTransfer(mapping, offset, destination.nativeHandle(), false)
    val count = lyraIoPositionValue(result)
    match lyraIoPositionStatus(result) {
        0 => ReadResult.Data(count),
        -1 => ReadResult.End(count),
        status => ReadResult.Failed(count, Error(fsError("mapped readAt", status))),
    }
}

/// A read-only range of a file, valid for I/O during the mapping callback.
pub class MappedFile {
    val mapping: ManagedHandle
    init(mapping: ManagedHandle) { this.mapping = mapping }

    /// Length of the mapped range in bytes.
    pub fn size(): Int { lyraFsMapSize(mapping) }

    /// Copy a prefix of the mapping into caller-owned storage. Offsets are relative to the mapping.
    /// Reaching the end before filling the destination returns `End` with the number of bytes copied.
    pub fn readAt(offset: Int, destination: MutableByteView): ReadResult { mappingRead(mapping, offset, destination) }
}

/// A shared writable range of a file, valid for I/O during the mapping callback.
pub class WritableMappedFile {
    val mapping: ManagedHandle
    init(mapping: ManagedHandle) { this.mapping = mapping }

    /// Length of the mapped range in bytes.
    pub fn size(): Int { lyraFsMapSize(mapping) }

    /// Copy a prefix of the mapping into caller-owned storage. Offsets are relative to the mapping.
    pub fn readAt(offset: Int, destination: MutableByteView): ReadResult { mappingRead(mapping, offset, destination) }

    /// Copy bytes from caller-owned storage into the shared mapping. The whole range must fit.
    /// A native error includes the number of bytes written before the error.
    pub fn writeAt(offset: Int, source: ByteView): Result<Int, TransferFailure> {
        val result = lyraFsMapTransfer(mapping, offset, source.nativeHandle(), true)
        val count = lyraIoPositionValue(result)
        val status = lyraIoPositionStatus(result)
        if status == 0 { Ok(count) } else { Err(TransferFailure(count, Error(fsError("mapped writeAt", status)))) }
    }

    /// Flush modified pages and ask the host filesystem to persist them to the file.
    pub fn sync(): Result<Unit, IoError> { filesystemChange("mapped sync", lyraFsMapSync(mapping)) }
}

/// Map an existing regular file read-only while running `body`. An absent length maps through the sampled end of the file.
/// The file offset may be unaligned. An empty range is valid. Coordinate with any process that can resize the file.
/// The mapping closes on callback exit, including failure. Escaped aliases report `Closed` on subsequent reads.
pub fn withMappedFile<T>(path: Path, body: (MappedFile) -> Result<T, IoError>, offset: Int = 0,
    length: Int? = None): Result<T, IoError> {
    val mapping = openMapping(path, offset, length, false)?
    defer lyraFsMapClose(mapping)
    body(MappedFile(mapping))
}

/// Map a writable range of an existing regular file. Writes update the shared file pages and cannot extend the file.
/// Use `sync` to request persistence. The range closes on callback exit, including failure.
pub fn withWritableMappedFile<T>(path: Path, body: (WritableMappedFile) -> Result<T, IoError>, offset: Int = 0,
    length: Int? = None): Result<T, IoError> {
    val mapping = openMapping(path, offset, length, true)?
    defer lyraFsMapClose(mapping)
    body(WritableMappedFile(mapping))
}

fn openMapping(path: Path, offset: Int, length: Int?, writable: Bool): Result<ManagedHandle, IoError> {
    if offset < 0 || (length ?? 0) < 0 { return Err(IoError(IoErrorKind.Invalid, "map file")) }
    val mapping = lyraFsMapOpen(path.bytes(), offset, length ?? -1, writable)
    val status = lyraFsMapStatus(mapping)
    if status == 0 { Ok(mapping) } else { Err(fsError("map file", status)) }
}
