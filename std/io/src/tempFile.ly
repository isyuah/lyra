extern fn lyraFsCreateTempFile(directory: Bytes, prefix: String): ManagedHandle;
extern fn lyraFsTempStatus(result: ManagedHandle): Int;
extern fn lyraFsTempPath(result: ManagedHandle): Bytes;
extern fn lyraFsTempHandle(result: ManagedHandle): ManagedHandle;

/// 已独占创建并打开的临时文件。调用方负责关闭句柄和删除路径。
pub struct TempFile(
    /// 实际创建的路径，可用于后续清理。
    pub val path: String,
    /// 已打开的可写句柄，无需再打开路径。
    pub val file: File
)

/// 在给定目录独占创建临时文件；`prefix` 是文件名开头，不能含路径分隔符、冒号或 NUL。
pub fn createTempFile(directory: String, prefix: String = "lyra-"): Result<TempFile, IoError> {
    val entry = createTempFile(directory.toBytes(), prefix)?
    Ok(TempFile(entry.path.toString().unwrap(), entry.file))
}

/// An exclusively created temporary file whose path retains the host's name bytes.
pub struct NativeTempFile(
    /// The path to remove after closing the file.
    pub val path: Bytes,
    /// The already open writable file handle.
    pub val file: File,
) {}

/// Create and open an exclusive temporary file using a native directory path.
/// Close the file and remove the returned path when finished.
pub fn createTempFile(directory: Bytes, prefix: String = "lyra-"): Result<NativeTempFile, IoError> {
    val result = lyraFsCreateTempFile(directory, prefix)
    val status = lyraFsTempStatus(result)
    if status == 0 { Ok(NativeTempFile(lyraFsTempPath(result), File(lyraFsTempHandle(result)))) }
    else { Err(ioError("createTempFile", status)) }
}
