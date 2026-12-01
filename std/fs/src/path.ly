import std.io.{IoError, IoErrorKind}
import std.os.{platform, Platform}
import std.url.{Url}

extern fn lyraFsJoinBytes(base: Bytes, part: Bytes): Bytes;
extern fn lyraFsPathIndex(path: Bytes, index: Int): Int;
extern fn lyraFsPathComponentStart(path: Bytes, after: Int): Int;
extern fn lyraFsPathComponentEnd(path: Bytes, start: Int): Int;
extern fn lyraFsPathNameStatus(name: Bytes): Int;
extern fn lyraFsPathNormalize(path: Bytes): Bytes;
extern fn lyraFsPathAbsolute(path: Bytes): Bool;
extern fn lyraFsPathRelative(path: Bytes, base: Bytes): ManagedHandle;
extern fn lyraFsPathCanonicalize(path: Bytes): ManagedHandle;
extern fn lyraUrlFromFilePath(path: Bytes): String;
extern fn lyraUrlFilePath(uri: String): Bytes;

const prefixEnd: Int = 0
const rootEnd: Int = 1
const firstComponent: Int = 2
const parentEnd: Int = 3
const nameStart: Int = 4
const extensionStart: Int = 5

/// A host filesystem path. Linux preserves arbitrary non-NUL name bytes and Windows uses UTF-8.
pub class Path {
    val raw: Bytes
    init(raw: Bytes) { this.raw = raw }

    /// Make a path from nonempty UTF-8 text with no NUL.
    pub static fn fromText(value: String): Result<Path, IoError> { Path.fromBytes(value.toBytes()) }

    /// Make a path from native bytes. On Windows the bytes must encode Unicode as UTF-8.
    pub static fn fromBytes(value: Bytes): Result<Path, IoError> {
        if value.size == 0 { return Err(IoError(IoErrorKind.Invalid, "Path")) }
        for index in 0..<value.size {
            if value[index] == 0 { return Err(IoError(IoErrorKind.Invalid, "Path")) }
        }
        if platform() == Platform.Windows && value.toString() == None { return Err(IoError(IoErrorKind.InvalidUtf8, "Path")) }
        Ok(Path(value))
    }

    /// Native path bytes, including names with no Unicode representation.
    pub fn bytes(): Bytes { raw }

    /// Decode the path as UTF-8 when it is representable as text.
    pub fn text(): String? { raw.toString() }

    /// Join a path with host separator and drive rules.
    pub fn join(part: Path): Path { Path(lyraFsJoinBytes(raw, part.raw)) }

    /// Remove the final path component when a parent is present in the spelling.
    pub fn parent(): Path? {
        val end = lyraFsPathIndex(raw, parentEnd)
        if end == 0 || end == raw.size { None } else { Some(Path(raw.slice(0..<end))) }
    }

    /// Final filename as native bytes. A root or trailing separator has no filename.
    pub fn name(): Bytes? {
        val start = lyraFsPathIndex(raw, nameStart)
        if start == raw.size { None } else { Some(raw.slice(start..<raw.size)) }
    }

    /// The Windows volume or UNC prefix, preserving its spelling, even for a drive-relative path.
    pub fn prefix(): Bytes? {
        val end = lyraFsPathIndex(raw, prefixEnd)
        if end == 0 { None } else { Some(raw.slice(0..<end)) }
    }

    /// The leading root spelling, including its prefix and separators when present.
    /// On Windows, a single leading separator gives a root relative to the current drive.
    pub fn root(): Path? {
        val end = lyraFsPathIndex(raw, rootEnd)
        if end == 0 { None } else { Some(Path(raw.slice(0..<end))) }
    }

    /// Components after the prefix and root, preserving native bytes and spelled `.` and `..` segments.
    pub fn components(): List<Bytes> {
        val parts: List<Bytes> = []
        var start = lyraFsPathIndex(raw, firstComponent)
        while start < raw.size {
            val end = lyraFsPathComponentEnd(raw, start)
            parts.add(raw.slice(start..<end))
            start = lyraFsPathComponentStart(raw, end)
        }
        parts
    }

    /// The filename before its final extension. A dot starting a hidden filename is part of the stem.
    pub fn stem(): Bytes? {
        val start = lyraFsPathIndex(raw, nameStart)
        if start == raw.size { None } else { Some(raw.slice(start..<lyraFsPathIndex(raw, extensionStart))) }
    }

    /// The final filename extension with its leading dot. A trailing dot is an extension of `b"."`.
    pub fn extension(): Bytes? {
        val start = lyraFsPathIndex(raw, extensionStart)
        if start == raw.size { None } else { Some(raw.slice(start..<raw.size)) }
    }

    /// Replace the filename, or append one to a root or a path ending with a separator.
    /// The replacement must be a single native filename.
    pub fn withName(value: Bytes): Result<Path, IoError> {
        replaceName(lyraFsPathIndex(raw, nameStart), value, "withName")
    }

    /// Replace or add the final extension. Supply the leading dot, or empty bytes to remove it.
    pub fn withExtension(value: Bytes): Result<Path, IoError> {
        val start = lyraFsPathIndex(raw, nameStart)
        val current = raw.slice(start..<raw.size)
        if current.size == 0 || current == b"." || current == b".." || (value.size != 0 && value[0] != 0x2e) {
            return Err(IoError(IoErrorKind.Invalid, "withExtension"))
        }
        val end = lyraFsPathIndex(raw, extensionStart)
        replaceName(start, raw.slice(start..<end) + value, "withExtension")
    }

    fn replaceName(start: Int, value: Bytes, operation: String): Result<Path, IoError> {
        val status = lyraFsPathNameStatus(value)
        if status != 0 { return Err(fsError(operation, status)) }
        Ok(if start == raw.size { join(Path(value)) } else { Path(raw.slice(0..<start) + value) })
    }

    /// Normalize separators and dot components lexically, without reading the filesystem.
    pub fn normalized(): Path { Path(lyraFsPathNormalize(raw)) }

    /// Resolve an existing path to an absolute path by following filesystem links.
    pub fn canonicalize(): Result<Path, IoError> {
        val result = lyraFsPathCanonicalize(raw)
        val status = lyraIoBytesStatus(result)
        if status == 0 { Path.fromBytes(lyraIoBytesValue(result)) } else { Err(fsError("canonicalize", status)) }
    }

    /// Compute a lexical path from `base`, considered a directory, to this path.
    /// Normalize dot components first and compare component spellings exactly. Windows volume and share names compare without case.
    /// Different roots or an unmatched leading `..` in `base` return `Invalid`.
    pub fn relativeTo(base: Path): Result<Path, IoError> {
        val result = lyraFsPathRelative(raw, base.raw)
        val status = lyraIoBytesStatus(result)
        if status == 0 { Ok(Path(lyraIoBytesValue(result))) } else { Err(fsError("relativeTo", status)) }
    }

    /// Encode an absolute native path as an RFC 8089 file URI. Linux name bytes are percent-encoded.
    /// Windows drive and UNC paths use slash separators and omit the extended-length prefix.
    pub fn toFileUri(): Result<Url, IoError> {
        val encoded = lyraUrlFromFilePath(raw)
        if encoded == "" { Err(IoError(IoErrorKind.Invalid, "toFileUri")) } else { Ok(Url.parse(encoded).unwrap()) }
    }

    /// Decode an absolute file URI, preserving native Linux bytes and Windows drive or UNC paths.
    /// The URI must omit credentials, a port, a query and a fragment. Only local authorities are accepted on Linux.
    pub static fn fromFileUri(uri: String): Result<Path, IoError> {
        val decoded = lyraUrlFilePath(uri)
        if decoded.size == 0 { return Err(IoError(IoErrorKind.Invalid, "fromFileUri")) }
        Path.fromBytes(decoded)
    }

    /// Decode the original spelling of a parsed file URI to a native path.
    pub static fn fromFileUri(uri: Url): Result<Path, IoError> { Path.fromFileUri(uri.toString()) }

    /// Whether the spelling includes a root and, on Windows, a volume or UNC prefix.
    pub fn isAbsolute(): Bool { lyraFsPathAbsolute(raw) }

    /// Compare the stored spelling. Host aliases and case folding are filesystem concerns.
    pub fn equals(other: Path): Bool { raw == other.raw }

    /// Hash the stored spelling with the language's byte hash.
    pub fn hashCode(): Int { raw.hashCode() }
}
