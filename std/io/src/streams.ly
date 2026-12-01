import std.sync.{Mutex, withLock}

/// Partial progress precedes end of input or a failure reported by the same read.
pub enum ReadResult {
    /// A prefix was filled and more data may be available.
    Data(Int),
    /// End of input, after filling the indicated prefix.
    End(Int),
    /// A read failed after filling the indicated prefix.
    Failed(Int, Error),
}

/// Bytes known to have been transferred before failure. With `uncertain`, the
/// indicated prefix is guaranteed and further progress could not be determined.
pub struct TransferFailure(
    /// Confirmed prefix length, in bytes.
    pub val count: Int,
    /// Original read or write error.
    pub val cause: Error,
    /// The downstream operation may have accepted more than `count` bytes.
    pub val uncertain: Bool = false,
) {
    /// Describe the underlying failure.
    pub fn message(): String { cause.message }
}

/// Synchronous input into caller-owned memory.
pub trait Reader {
    /// Fill a prefix of `destination`. An empty range returns `Data(0)` without consuming input.
    fn readInto(destination: MutableByteView): ReadResult
}

/// Synchronous output from a borrowed byte range.
pub trait Writer {
    /// Return the accepted prefix length. A nonempty successful write makes progress.
    fn writeSome(source: ByteView): Result<Int, TransferFailure>
}

/// Asynchronous input into caller-owned memory.
pub trait AsyncReader {
    /// Wait for input and fill a prefix. A suspended native read retains its buffer lease until safe completion.
    async fn readInto(destination: MutableByteView): ReadResult
}

/// Asynchronous output from a borrowed byte range.
pub trait AsyncWriter {
    /// Wait until the downstream accepts a prefix or reports a failure with its known progress.
    async fn writeSome(source: ByteView): Result<Int, TransferFailure>
}

/// Random access to a byte source without changing its sequential position.
pub trait ReaderAt {
    /// Fill a prefix from a nonnegative byte offset, retaining EOF and partial failure.
    fn readAt(offset: Int, destination: MutableByteView): ReadResult
}

/// Random access to a byte sink without changing its sequential position.
pub trait WriterAt {
    /// Write a prefix at a nonnegative byte offset and retain the accepted byte count.
    fn writeAt(offset: Int, source: ByteView): Result<Int, TransferFailure>
}

/// A stream with a seekable sequential cursor.
pub trait Seeker {
    /// Move the cursor relative to `origin` and return the new absolute offset.
    fn seek(offset: Int, origin: SeekOrigin): Result<Int, IoError>
}

/// A writable stream that can flush its buffered bytes.
pub trait Flusher {
    /// Error type reported by the downstream operation.
    type FlushError
    /// Flush buffered bytes to the downstream writer.
    fn flush(): Result<Unit, FlushError>
}

/// Persist previously written file data using the host filesystem's sync operation.
pub trait Syncer {
    /// Request host persistence and return any I/O failure.
    fn sync(): Result<Unit, IoError>
}

/// Adapts a synchronous reader to the blocking worker pool and borrows it for each read.
pub class BlockingReader<T: Reader> {
    val source: T
    /// Wrap a synchronous input stream.
    pub init(source: T) { this.source = source }
    /// Run each synchronous read on the blocking pool.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        match await destination.withWriteLease<ReadResult>(async (view: MutableByteView): ReadResult => {
            await blocking { source.readInto(view) }
        }) {
            Ok(result) => result,
            Err(error) => ReadResult.Failed(0, Error(error)),
        }
    }
}

/// Adapts a synchronous writer to the blocking worker pool and borrows it for each write.
pub class BlockingWriter<T: Writer> {
    val sink: T
    /// Wrap a synchronous output stream.
    pub init(sink: T) { this.sink = sink }
    /// Run each synchronous write on the blocking pool.
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        match await source.withReadLease<Result<Int, TransferFailure>>(async (view: ByteView): Result<Int, TransferFailure> => {
            await blocking { sink.writeSome(view) }
        }) {
            Ok(result) => result,
            Err(error) => Err(TransferFailure(0, Error(error))),
        }
    }
}

/// An immutable byte sequence as a synchronous stream with its own cursor.
pub class MemoryReader {
    val source: ByteView
    val mutex: Mutex = Mutex()
    var offset: Int = 0

    /// Start an independent cursor over the half-open range of `bytes`, defaulting to the whole sequence.
    pub init(bytes: Bytes, start: Int = 0, end: Int? = None) {
        source = ByteView.of(bytes).slice(start, end ?? bytes.size)
    }

    /// Copy the next prefix and report EOF when the cursor reaches the end.
    pub fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        withLock(mutex) {
            val result = readAt(offset, destination)
            offset += checkedRead(result, destination.size)
            result
        }
    }

    /// Copy from an absolute byte offset without affecting subsequent sequential reads.
    pub fn readAt(offset: Int, destination: MutableByteView): ReadResult {
        if offset < 0 { return ReadResult.Failed(0, Error(IoError(IoErrorKind.Invalid, "readAt"))) }
        if destination.size == 0 { return ReadResult.Data(0) }
        if offset >= source.size { return ReadResult.End(0) }
        val remaining = source.size - offset
        val count = if remaining < destination.size { remaining } else { destination.size }
        match destination.copyFrom(source.slice(offset, offset + count)) {
            Err(error) => ReadResult.Failed(0, Error(error)),
            Ok(_) => if count == remaining { ReadResult.End(count) } else { ReadResult.Data(count) },
        }
    }
}

/// A bounded synchronous writer which borrows a writable range.
pub class BufferWriter {
    val destination: MutableByteView
    val mutex: Mutex = Mutex()
    var offset: Int = 0

    /// Start at the beginning of the given writable range.
    pub init(destination: MutableByteView) { this.destination = destination }

    /// Copy the largest prefix that fits. A full range reports an error on the next nonempty write.
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if source.size == 0 { return Ok(0) }
        withLock(mutex) {
            val remaining = destination.size - offset
            if remaining == 0 { return Err(TransferFailure(0, Error("byte buffer is full"))) }
            val count = if remaining < source.size { remaining } else { source.size }
            match destination.slice(offset, offset + count).copyFrom(source.slice(0, count)) {
                Err(error) => Err(TransferFailure(0, Error(error))),
                Ok(_) => { offset += count; Ok(count) },
            }
        }
    }

    /// Number of bytes written since construction.
    pub fn written(): Int { withLock(mutex) { offset } }
}

fn addProgress(offset: Int, failure: TransferFailure): TransferFailure {
    TransferFailure(offset + failure.count, failure.cause, failure.uncertain)
}

fn checkedRead(result: ReadResult, capacity: Int): Int {
    val count = match result { Data(count) => count, End(count) => count, Failed(count, _) => count }
    if count < 0 || count > capacity { throw Exception("Reader reported an invalid byte count") }
    if count == 0 && capacity > 0 {
        if let Data(_) = result { throw Exception("Reader made no progress") }
    }
    count
}

fn checkedWrite(count: Int, capacity: Int): Int {
    if count <= 0 || count > capacity { throw Exception("Writer reported an invalid byte count") }
    count
}

/// Fill the whole range or report the prefix length reached on early EOF or failure.
pub fn readExact<R: Reader>(source: R, destination: MutableByteView): Result<Unit, TransferFailure> {
    var offset = 0
    while offset < destination.size {
        val result = source.readInto(destination.slice(offset, destination.size))
        offset += checkedRead(result, destination.size - offset)
        match result {
            Failed(_, error) => { return Err(TransferFailure(offset, error)) },
            End(_) => { if offset < destination.size { return Err(TransferFailure(offset, Error("unexpected end of input"))) } },
            Data(_) => {},
        }
    }
    Ok({})
}

/// Await enough input to fill the range, reporting progress on early EOF or failure.
pub async fn readExactAsync<R: AsyncReader>(source: R, destination: MutableByteView): Result<Unit, TransferFailure> {
    if destination.size == 0 { return Ok({}) }
    match await destination.withWriteLease<Result<Unit, TransferFailure>>((view: MutableByteView) => { fillAsync(source, view) }) {
        Ok(result) => result,
        Err(error) => Err(TransferFailure(0, Error(error))),
    }
}

async fn fillAsync<R: AsyncReader>(source: R, destination: MutableByteView): Result<Unit, TransferFailure> {
    var offset = 0
    while offset < destination.size {
        val result = await source.readInto(destination.slice(offset, destination.size))
        offset += checkedRead(result, destination.size - offset)
        match result {
            Failed(_, error) => { return Err(TransferFailure(offset, error)) },
            End(_) => { if offset < destination.size { return Err(TransferFailure(offset, Error("unexpected end of input"))) } },
            Data(_) => {},
        }
    }
    Ok({})
}

/// Send the whole source by retrying short writes, and report cumulative progress on failure.
pub fn writeAll<W: Writer>(sink: W, source: ByteView): Result<Unit, TransferFailure> {
    var offset = 0
    while offset < source.size {
        match sink.writeSome(source.slice(offset, source.size)) {
            Ok(count) => { offset += checkedWrite(count, source.size - offset) },
            Err(error) => { return Err(addProgress(offset, error)) },
        }
    }
    Ok({})
}

/// Await enough downstream capacity to send the entire source, preserving known failure progress.
pub async fn writeAllAsync<W: AsyncWriter>(sink: W, source: ByteView): Result<Unit, TransferFailure> {
    if source.size == 0 { return Ok({}) }
    match await source.withReadLease<Result<Unit, TransferFailure>>((view: ByteView) => { sendAsync(sink, view) }) {
        Ok(result) => result,
        Err(error) => Err(TransferFailure(0, Error(error))),
    }
}

async fn sendAsync<W: AsyncWriter>(sink: W, source: ByteView): Result<Unit, TransferFailure> {
    var offset = 0
    while offset < source.size {
        match await sink.writeSome(source.slice(offset, source.size)) {
            Ok(count) => { offset += checkedWrite(count, source.size - offset) },
            Err(error) => { return Err(addProgress(offset, error)) },
        }
    }
    Ok({})
}

fn copyFailure(total: Int, read: ReadResult, write: TransferFailure): TransferFailure {
    val cause = match read { Failed(_, error) => write.cause.withSuppressed(error), _ => write.cause }
    TransferFailure(total + write.count, cause, write.uncertain)
}

/// Copy between borrowed streams. Reuse one buffer and forward partial data before reporting a read error.
pub fn copy<R: Reader, W: Writer>(source: R, sink: W, buffer: ByteBuffer = ByteBuffer(65536)): Result<Int, TransferFailure> {
    if buffer.capacity == 0 { return Err(TransferFailure(0, Error("copy requires a nonempty buffer"))) }
    val destination = buffer.writable()
    val view = destination.view()
    var total = 0
    while true {
        val read = source.readInto(destination)
        val count = checkedRead(read, destination.size)
        if let Err(error) = writeAll(sink, view.slice(0, count)) { return Err(copyFailure(total, read, error)) }
        total += count
        match read {
            End(_) => { break },
            Failed(_, error) => { return Err(TransferFailure(total, error)) },
            Data(_) => {},
        }
    }
    Ok(total)
}

/// Copy between borrowed asynchronous streams using one reusable buffer. Forward a read's valid prefix before handling its terminal result.
pub async fn copyAsync<R: AsyncReader, W: AsyncWriter>(source: R, sink: W, buffer: ByteBuffer = ByteBuffer(65536)): Result<Int, TransferFailure> {
    if buffer.capacity == 0 { return Err(TransferFailure(0, Error("copy requires a nonempty buffer"))) }
    match await buffer.writable().withWriteLease<Result<Int, TransferFailure>>((view: MutableByteView) => { copyWithBuffer(source, sink, view) }) {
        Ok(result) => result,
        Err(error) => Err(TransferFailure(0, Error(error))),
    }
}

async fn copyWithBuffer<R: AsyncReader, W: AsyncWriter>(source: R, sink: W, destination: MutableByteView): Result<Int, TransferFailure> {
    val view = destination.view()
    var total = 0
    while true {
        val read = await source.readInto(destination)
        val count = checkedRead(read, destination.size)
        if let Err(error) = await sendAsync(sink, view.slice(0, count)) { return Err(copyFailure(total, read, error)) }
        total += count
        match read {
            End(_) => { break },
            Failed(_, error) => { return Err(TransferFailure(total, error)) },
            Data(_) => {},
        }
    }
    Ok(total)
}
