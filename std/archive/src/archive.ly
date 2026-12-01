import std.fs.{SymlinkKind}
import std.io.{ByteBuffer, MutableByteView, ReadResult, Reader, ReaderAt, Writer, writeAll}
import std.sync.{AtomicInt}
import std.text.{StringOps}
import std.time.{Instant}

extern fn lyraArchiveOpenRead(format: Int, length: Int, callback: CPtr, context: CPtr): ManagedHandle;
extern fn lyraArchiveOpenWrite(format: Int, zip64: Bool, callback: CPtr, context: CPtr): ManagedHandle;
extern fn lyraArchiveOpenStatus(result: ManagedHandle): Int;
extern fn lyraArchiveOpenState(result: ManagedHandle): ManagedHandle;
extern fn lyraArchiveOpenDetail(result: ManagedHandle): Bytes;
extern fn lyraArchiveDetail(state: ManagedHandle): Bytes;
extern fn lyraArchiveClose(state: ManagedHandle): Unit;
extern fn lyraArchiveNext(state: ManagedHandle): Int;
extern fn lyraArchiveKind(state: ManagedHandle): Int;
extern fn lyraArchiveName(state: ManagedHandle): Bytes;
extern fn lyraArchiveLink(state: ManagedHandle): Bytes;
extern fn lyraArchiveNumber(state: ManagedHandle, field: Int): Int;
extern fn lyraArchiveRead(state: ManagedHandle, destination: ManagedHandle): Int;
extern fn lyraArchiveWriteHeader(state: ManagedHandle, path: String, kind: Int, target: String, directoryLink: Bool,
    size: Int, mode: Int, uid: Int, gid: Int, modified: Int, modifiedNs: Int, accessed: Int, accessedNs: Int): Int;
extern fn lyraArchiveWrite(state: ManagedHandle, source: ManagedHandle): Int;
extern fn lyraArchiveFinishEntry(state: ManagedHandle): Int;
extern fn lyraArchiveFinish(state: ManagedHandle): Int;
extern fn lyraArchiveCopyIn(source: CPtr, destination: ManagedHandle): Int;
extern fn lyraArchiveCopyOut(destination: CPtr, source: ManagedHandle): Int;

/// Container formats for archive writing.
pub enum ArchiveFormat {
    /// TAR with POSIX PAX extensions for metadata and long names.
    Tar,
    /// ZIP with automatic ZIP64 records when size or offsets exceed ordinary ZIP limits.
    Zip,
}

/// Entry types identified by an archive header.
pub enum ArchiveKind {
    /// Regular file with a logical byte size and a readable payload.
    Regular,
    /// Directory, including an explicitly recorded empty directory.
    Directory,
    /// Symbolic link and its stored target spelling and file or directory hint.
    Symlink(String, SymlinkKind),
    /// Another name for a regular archive member. The string is its archive path.
    Hardlink(String),
    /// A special entry type exposed by the header reader but unavailable for extraction.
    Other,
}

/// Numeric ownership and available times are recorded independently of the entry's kind.
/// File size is the logical byte length. A hard link has no payload of its own.
pub struct ArchiveEntry(
    /// UTF-8 path relative to the archive root, using `/` between components.
    pub val path: String,
    /// Entry type and link target information when applicable.
    pub val kind: ArchiveKind,
    /// Logical file size in bytes. Entries without a payload use zero.
    pub val size: Int = 0,
    /// POSIX permissions and special bits when supplied by the archive.
    pub val mode: UInt? = None,
    /// Numeric owning user ID when present in the header.
    pub val uid: UInt? = None,
    /// Numeric owning group ID when present in the header.
    pub val gid: UInt? = None,
    /// Last modification time with the precision supplied by the format.
    pub val modified: Instant? = None,
    /// Access time when recorded by the archive.
    pub val accessed: Instant? = None,
) {}

/// Categories used by archive streams, mounts, and extraction.
pub enum ArchiveErrorKind {
    /// Invalid paths, contradictory entries, or unsupported values for an API parameter.
    Invalid,
    /// The reader or writer has already released its underlying resources.
    Closed,
    /// The same reader or writer is already executing another operation.
    Busy,
    /// The input has malformed headers or inconsistent entry data.
    Malformed,
    /// The selected format or operation cannot represent the requested entry.
    Unsupported,
    /// A configured entry or extraction byte limit was exceeded.
    Limit,
    /// The archive or regular file payload could not be read from its source.
    Read,
    /// The archive output could not be completed.
    Write,
    /// Extraction, filesystem metadata restoration, or cleanup failed.
    Restore,
    /// A failure from the native archive implementation.
    Native,
}

/// An archive error with the affected path and underlying cause when available.
pub struct ArchiveError(
    /// Category suitable for branching on a failure.
    pub val kind: ArchiveErrorKind,
    /// Diagnostic returned by the failing archive operation.
    pub val detail: String,
    /// Affected archive member, destination, or staging directory when known.
    pub val path: String? = None,
    /// Underlying stream or filesystem failure, with cleanup failures when available.
    pub val cause: Error? = None,
) {
    /// Format the detail, affected path, and cause for a diagnostic.
    pub fn message(): String {
        val location = if let Some(name) = path { " for " + name } else { "" }
        val reason = if let Some(error) = cause { " (" + error.message + ")" } else { "" }
        "archive" + location + ": " + detail + reason
    }
}

const archiveChunk: Int = 32768

fn formatNumber(format: ArchiveFormat): Int { match format { Tar => 0, Zip => 1 } }

fn pathComponent(part: String): Bool {
    for byte in part.toBytes() {
        if byte == 0 || byte == 58 || byte == 92 { return false }
    }
    true
}

fn normalizedName(name: String): Result<String, ArchiveError> {
    if name == "" || name.startsWith("/") { return Err(ArchiveError(ArchiveErrorKind.Invalid, "entry path must be relative", Some(name))) }
    val parts = name.split("/")
    var normalized = ""
    for index in 0..<parts.size {
        val part = parts[index]
        if part == "." || (part == "" && index == parts.size - 1) { continue }
        if part == "" || part == ".." || !pathComponent(part) {
            return Err(ArchiveError(ArchiveErrorKind.Invalid, "invalid archive path component", Some(name)))
        }
        if normalized != "" { normalized += "/" }
        normalized += part
    }
    Ok(if normalized == "" { "." } else { normalized })
}

fn timeField(value: Instant?, nanos: Bool): Int {
    match value { Some(time) => if nanos { time.nanosecond } else { time.unixSeconds }, None => -1 }
}

fn nativeError(status: Int, fallback: ArchiveErrorKind, detail: Bytes, cause: Error? = None): ArchiveError {
    val kind = match status {
        2 => ArchiveErrorKind.Invalid, 3 => ArchiveErrorKind.Closed, 4 => ArchiveErrorKind.Busy,
        5 => ArchiveErrorKind.Malformed, 6 => ArchiveErrorKind.Unsupported, _ => fallback,
    }
    val message = detail.toString() ?? "invalid native archive diagnostic"
    ArchiveError(kind, if message == "" { "archive operation failed" } else { message }, cause: cause)
}

class ArchiveCallback {
    var failure: Error? = None
    fn take(callback: CCallback): Error? {
        val current = failure
        failure = None
        if let Some(error) = callback.takeError() { Some(Error(error.message)) } else { current }
    }
    fn fail(cause: Error): Int { failure = Some(cause); -1 }
}

fn openFailure(opened: ManagedHandle, callback: CCallback, transfer: ArchiveCallback, fallback: ArchiveErrorKind): ArchiveError {
    val cause = transfer.take(callback)
    unsafe { callback.close() }
    nativeError(lyraArchiveOpenStatus(opened), fallback, lyraArchiveOpenDetail(opened), cause)
}

fn entryTime(state: ManagedHandle, seconds: Int, nanos: Int): Instant? {
    Instant.fromUnix(lyraArchiveNumber(state, seconds), lyraArchiveNumber(state, nanos)).toOption()
}

fn currentEntry(state: ManagedHandle): Result<ArchiveEntry, ArchiveError> {
    val name = lyraArchiveName(state).toString().toResult { ArchiveError(ArchiveErrorKind.Malformed, "archive path is not UTF-8") }?
    val path = normalizedName(name)?
    val kind = match lyraArchiveKind(state) {
        0 => ArchiveKind.Regular,
        1 => ArchiveKind.Directory,
        2 => {
            val target = lyraArchiveLink(state).toString().toResult { ArchiveError(ArchiveErrorKind.Malformed, "link target is not UTF-8", Some(path)) }?
            val linkKind = if lyraArchiveNumber(state, 8) != 0 { SymlinkKind.Directory } else { SymlinkKind.File }
            ArchiveKind.Symlink(target, linkKind)
        },
        3 => {
            val target = lyraArchiveLink(state).toString().toResult { ArchiveError(ArchiveErrorKind.Malformed, "hard link target is not UTF-8", Some(path)) }?
            ArchiveKind.Hardlink(normalizedName(target)?)
        },
        _ => ArchiveKind.Other,
    }
    val size = if kind == ArchiveKind.Regular { lyraArchiveNumber(state, 0) } else { 0 }
    if size < 0 { return Err(ArchiveError(ArchiveErrorKind.Malformed, "missing entry size", Some(path))) }
    Ok(ArchiveEntry(path, kind, size, lyraArchiveNumber(state, 1).toUIntChecked(), lyraArchiveNumber(state, 2).toUIntChecked(),
        lyraArchiveNumber(state, 3).toUIntChecked(), entryTime(state, 4, 5), entryTime(state, 6, 7)))
}

/// A header cursor and a borrowed reader for the current file. The source's cursor stays untouched.
pub class ArchiveReader {
    val state: ManagedHandle
    val callback: CCallback
    val transfer: ArchiveCallback
    val busy: AtomicInt = AtomicInt()
    val maxEntries: Int
    var entries: Int = 0
    var ended: Bool = false
    var closed: Bool = false
    var regular: Bool = false

    init(state: ManagedHandle, callback: CCallback, transfer: ArchiveCallback, maxEntries: Int) {
        this.state = state
        this.callback = callback
        this.transfer = transfer
        this.maxEntries = maxEntries
    }

    /// Open a positioned byte source. `length` is its fixed readable byte length, and `format` defaults to automatic detection.
    pub static fn open<R: ReaderAt>(source: R, length: Int, format: ArchiveFormat? = None, maxEntries: Int = 100000): Result<ArchiveReader, ArchiveError> {
        if length < 0 || maxEntries < 0 { return Err(ArchiveError(ArchiveErrorKind.Invalid, "negative archive size or entry limit")) }
        val input = ByteBuffer(archiveChunk)
        val transfer = ArchiveCallback()
        val callback = unsafe { CCallback.register((address: CPtr, offset: Int, requested: Int): Int => {
            val destination = input.writable(0, requested)
            val result = source.readAt(offset, destination)
            val count = match result {
                Data(count) | End(count) => count,
                Failed(_, cause) => { return transfer.fail(cause) },
            }
            if count < 0 || count > requested { throw Exception("ReaderAt reported an invalid byte count") }
            if count > 0 { lyraArchiveCopyOut(address, input.view(0, count).nativeHandle()) } else { 0 }
        }, fallback: -1) }
        val kind = format.map { formatNumber(it) } ?? 2
        val opened = unsafe { lyraArchiveOpenRead(kind, length, callback.function(), callback.context()) }
        if lyraArchiveOpenStatus(opened) != 0 { return Err(openFailure(opened, callback, transfer, ArchiveErrorKind.Read)) }
        Ok(ArchiveReader(lyraArchiveOpenState(opened), callback, transfer, maxEntries))
    }

    fn release(): Unit {
        lyraArchiveClose(state)
        regular = false
        closed = true
    }

    fn failure(status: Int): ArchiveError {
        val error = nativeError(status, ArchiveErrorKind.Read, lyraArchiveDetail(state), transfer.take(callback))
        if status != 4 { release() }
        error
    }

    /// Advance to the next header. Any unread payload of the preceding entry is skipped.
    pub fn next(): Result<ArchiveEntry?, ArchiveError> {
        if !busy.compareExchange(0, 1) { return Err(ArchiveError(ArchiveErrorKind.Busy, "reader is in use")) }
        defer busy.store(0)
        if ended { return Ok(None) }
        if closed { return Err(ArchiveError(ArchiveErrorKind.Closed, "reader is closed")) }
        val status = lyraArchiveNext(state)
        if status == 1 { ended = true; release(); return Ok(None) }
        if status != 0 { return Err(failure(status)) }
        if entries == maxEntries { release(); return Err(ArchiveError(ArchiveErrorKind.Limit, "archive entry count exceeds the limit")) }
        entries += 1
        match currentEntry(state) {
            Ok(entry) => { regular = entry.kind == ArchiveKind.Regular; Ok(Some(entry)) },
            Err(error) => { release(); Err(error) },
        }
    }

    /// Read the current regular file. EOF confirms the native format completed the entry.
    pub fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        if !busy.compareExchange(0, 1) { return ReadResult.Failed(0, Error(ArchiveError(ArchiveErrorKind.Busy, "reader is in use"))) }
        defer busy.store(0)
        if closed { return ReadResult.Failed(0, Error(ArchiveError(ArchiveErrorKind.Closed, "reader is closed"))) }
        if !regular { return ReadResult.Failed(0, Error(ArchiveError(ArchiveErrorKind.Invalid, "current entry has no file data"))) }
        val count = lyraArchiveRead(state, destination.nativeHandle())
        if count < 0 { ReadResult.Failed(0, Error(failure(-count))) }
        else if count == 0 { ReadResult.End(0) }
        else { ReadResult.Data(count) }
    }

    /// Release the archive reader without closing the byte source.
    pub fn close(): Result<Unit, ArchiveError> {
        if !busy.compareExchange(0, 1) { return Err(ArchiveError(ArchiveErrorKind.Busy, "reader is in use")) }
        defer busy.store(0)
        release()
        Ok({})
    }
}

/// Stream an archive to a borrowed byte sink. `finish` writes the archive footer.
pub class ArchiveWriter {
    val format: ArchiveFormat
    val state: ManagedHandle
    val callback: CCallback
    val transfer: ArchiveCallback
    val busy: AtomicInt = AtomicInt()
    var closed: Bool = false
    var finished: Bool = false

    init(format: ArchiveFormat, state: ManagedHandle, callback: CCallback, transfer: ArchiveCallback) {
        this.format = format
        this.state = state
        this.callback = callback
        this.transfer = transfer
    }

    /// Create a PAX or ZIP writer. `zip64` explicitly emits ZIP64 structures for small ZIPs as well.
    pub static fn open<W: Writer>(sink: W, format: ArchiveFormat, zip64: Bool = false): Result<ArchiveWriter, ArchiveError> {
        if zip64 && format == ArchiveFormat.Tar { return Err(ArchiveError(ArchiveErrorKind.Invalid, "ZIP64 requires ZIP format")) }
        val output = ByteBuffer(archiveChunk)
        val transfer = ArchiveCallback()
        val callback = unsafe { CCallback.register((address: CPtr, length: Int): Int => {
            val destination = output.writable(0, length)
            val copied = lyraArchiveCopyIn(address, destination.nativeHandle())
            if copied != length { throw Exception("archive output buffer is busy") }
            match writeAll(sink, destination.view()) {
                Ok(_) => length,
                Err(error) => transfer.fail(Error(error)),
            }
        }, fallback: -1) }
        val opened = unsafe { lyraArchiveOpenWrite(formatNumber(format), zip64, callback.function(), callback.context()) }
        if lyraArchiveOpenStatus(opened) != 0 { return Err(openFailure(opened, callback, transfer, ArchiveErrorKind.Write)) }
        Ok(ArchiveWriter(format, lyraArchiveOpenState(opened), callback, transfer))
    }

    fn release(): Unit { lyraArchiveClose(state); closed = true }

    fn failure(status: Int): ArchiveError {
        val cause = transfer.take(callback)
        val error = nativeError(status, ArchiveErrorKind.Write, lyraArchiveDetail(state), cause)
        release()
        error
    }

    fn header(entry: ArchiveEntry): Result<Unit, ArchiveError> {
        val path = normalizedName(entry.path)?
        val mode = entry.mode ?? (if entry.kind == ArchiveKind.Directory { 493 } else { 420 })
        if mode > 4095 || (entry.uid ?? 0) >= 4294967295 || (entry.gid ?? 0) >= 4294967295 || entry.size < 0 ||
            (entry.kind != ArchiveKind.Regular && entry.size != 0) || (path == "." && entry.kind != ArchiveKind.Directory) {
            return Err(ArchiveError(ArchiveErrorKind.Invalid, "invalid archive entry metadata", Some(path)))
        }
        var target = ""
        var directory = false
        val kind = match entry.kind {
            Regular => 0,
            Directory => 1,
            Symlink(name, linkKind) => {
                if name == "" || !pathComponent(name) { return Err(ArchiveError(ArchiveErrorKind.Invalid, "invalid symbolic link target", Some(path))) }
                target = name
                directory = linkKind == SymlinkKind.Directory
                2
            },
            Hardlink(name) => {
                if format == ArchiveFormat.Zip { return Err(ArchiveError(ArchiveErrorKind.Unsupported, "ZIP does not encode hard links", Some(path))) }
                target = normalizedName(name)?
                3
            },
            Other => { return Err(ArchiveError(ArchiveErrorKind.Unsupported, "unsupported archive entry type", Some(path))) },
        }
        val status = lyraArchiveWriteHeader(state, path, kind, target, directory, entry.size, mode.toIntChecked().unwrap(),
            entry.uid.flatMap { it.toIntChecked() } ?? -1, entry.gid.flatMap { it.toIntChecked() } ?? -1,
            timeField(entry.modified, false), timeField(entry.modified, true), timeField(entry.accessed, false), timeField(entry.accessed, true))
        if status != 0 { Err(failure(status)) } else { Ok({}) }
    }

    fn finishEntry(): Result<Unit, ArchiveError> {
        val status = lyraArchiveFinishEntry(state)
        if status != 0 { Err(failure(status)) } else { Ok({}) }
    }

    /// Write a regular file. Consume exactly the declared number of bytes and leave any following input unread.
    pub fn add<R: Reader>(entry: ArchiveEntry, source: R, buffer: ByteBuffer = ByteBuffer(65536)): Result<Unit, ArchiveError> {
        if !busy.compareExchange(0, 1) { return Err(ArchiveError(ArchiveErrorKind.Busy, "writer is in use")) }
        defer busy.store(0)
        if closed { return Err(ArchiveError(ArchiveErrorKind.Closed, "writer is closed")) }
        if entry.kind != ArchiveKind.Regular || buffer.capacity == 0 {
            return Err(ArchiveError(ArchiveErrorKind.Invalid, "regular file and nonempty buffer required", Some(entry.path)))
        }
        header(entry)?
        var finishedEntry = false
        defer { if !finishedEntry { release() } }
        var left = entry.size
        while left != 0 {
            val requested = if left > buffer.capacity { buffer.capacity } else { left }
            val result = source.readInto(buffer.writable(0, requested))
            val count = match result { Data(n) => n, End(n) => n, Failed(n, _) => n }
            if count < 0 || count > requested { throw Exception("Reader reported an invalid byte count") }
            if count != 0 {
                val written = lyraArchiveWrite(state, buffer.view(0, count).nativeHandle())
                if written < 0 { return Err(failure(-written)) }
                if written != count { return Err(ArchiveError(ArchiveErrorKind.Write, "archive sink did not consume its input", Some(entry.path))) }
                left -= count
            }
            if let Failed(_, cause) = result { return Err(ArchiveError(ArchiveErrorKind.Read, "entry source failed", Some(entry.path), Some(cause))) }
            if count == 0 { return Err(ArchiveError(ArchiveErrorKind.Read, "entry source ended early", Some(entry.path))) }
        }
        finishEntry()?
        finishedEntry = true
        Ok({})
    }

    /// Write a directory or link header. Only PAX supports archive hard-link entries.
    pub fn addEntry(entry: ArchiveEntry): Result<Unit, ArchiveError> {
        if !busy.compareExchange(0, 1) { return Err(ArchiveError(ArchiveErrorKind.Busy, "writer is in use")) }
        defer busy.store(0)
        if closed { return Err(ArchiveError(ArchiveErrorKind.Closed, "writer is closed")) }
        if entry.kind == ArchiveKind.Regular { return Err(ArchiveError(ArchiveErrorKind.Invalid, "use add for regular files", Some(entry.path))) }
        header(entry)?
        finishEntry()
    }

    /// Write the footer and release native resources, leaving the sink open.
    pub fn finish(): Result<Unit, ArchiveError> {
        if !busy.compareExchange(0, 1) { return Err(ArchiveError(ArchiveErrorKind.Busy, "writer is in use")) }
        defer busy.store(0)
        if finished { return Ok({}) }
        if closed { return Err(ArchiveError(ArchiveErrorKind.Closed, "writer is closed")) }
        val status = lyraArchiveFinish(state)
        if status != 0 { return Err(failure(status)) }
        closed = true
        finished = true
        Ok({})
    }

    /// Abort writing and release resources without writing the footer or closing the sink.
    pub fn close(): Result<Unit, ArchiveError> {
        if !busy.compareExchange(0, 1) { return Err(ArchiveError(ArchiveErrorKind.Busy, "writer is in use")) }
        defer busy.store(0)
        release()
        Ok({})
    }
}
