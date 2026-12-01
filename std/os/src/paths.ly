import std.io.{IoError, IoErrorKind}

extern fn lyraOsSystemName(kind: Int): ManagedHandle;
extern fn lyraOsSystemNameStatus(result: ManagedHandle): Int;
extern fn lyraOsSystemNameBytes(result: ManagedHandle): Bytes;
extern fn lyraOsProcessId(parent: Bool): Int;

fn systemBytes(kind: Int, operation: String): Result<Bytes, IoError> {
    val result = lyraOsSystemName(kind)
    val status = lyraOsSystemNameStatus(result)
    if status != 0 { Err(osError(operation, status)) } else { Ok(lyraOsSystemNameBytes(result)) }
}

fn systemText(kind: Int, operation: String): Result<String, IoError> {
    val bytes = systemBytes(kind, operation)?
    bytes.toString().toResult { IoError(IoErrorKind.InvalidUtf8, operation) }
}

/// Absolute path of the current executable, preserving native bytes.
pub fn executablePathBytes(): Result<Bytes, IoError> { systemBytes(0, "executablePath") }
/// Absolute executable path as UTF-8 text.
pub fn executablePath(): Result<String, IoError> { systemText(0, "executablePath") }

/// Current user's home directory, preserving native bytes.
pub fn homeDirBytes(): Result<Bytes, IoError> { systemBytes(1, "homeDir") }
/// Current user's home directory as UTF-8 text.
pub fn homeDir(): Result<String, IoError> { systemText(1, "homeDir") }

/// The host's temporary-file directory, preserving native bytes.
pub fn tempDirBytes(): Result<Bytes, IoError> { systemBytes(2, "tempDir") }
/// The host's temporary-file directory as UTF-8 text.
pub fn tempDir(): Result<String, IoError> { systemText(2, "tempDir") }

/// The system hostname as UTF-8 text.
pub fn hostname(): Result<String, IoError> { systemText(3, "hostname") }
/// ID of the running process on this host.
pub fn processId(): Int { lyraOsProcessId(false) }
/// ID of the parent process as reported by the host.
pub fn parentProcessId(): Int { lyraOsProcessId(true) }
