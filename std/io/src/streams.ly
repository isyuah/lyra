import std.sync.{Mutex, withLock}

/// Partial progress precedes end of input or a failure reported by the same read.
pub enum ReadResult {
    Data(Int),
    End(Int),
    Failed(Int, Error),
}

/// Bytes known to have been transferred before failure. With `uncertain`, the
/// indicated prefix is guaranteed and further progress could not be determined.
pub struct TransferFailure(pub val count: Int, pub val cause: Error, pub val uncertain: Bool = false) {
    pub fn message(): String { cause.message }
}

pub trait Reader {
    fn readInto(destination: MutableByteView): ReadResult
}

pub trait Writer {
    fn writeSome(source: ByteView): Result<Int, TransferFailure>
}

pub trait AsyncReader {
    async fn readInto(destination: MutableByteView): ReadResult
}

pub trait AsyncWriter {
    async fn writeSome(source: ByteView): Result<Int, TransferFailure>
}

pub class BlockingReader<T: Reader> {
    val source: T
    pub init(source: T) { this.source = source }
    /// Run each synchronous read on the blocking pool.
    pub async fn readInto(destination: MutableByteView): ReadResult { await blocking { source.readInto(destination) } }
}

pub class BlockingWriter<T: Writer> {
    val sink: T
    pub init(sink: T) { this.sink = sink }
    /// Run each synchronous write on the blocking pool.
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> { await blocking { sink.writeSome(source) } }
}

/// An immutable byte sequence as a synchronous stream with its own cursor.
pub class MemoryReader {
    val source: ByteView
    val mutex: Mutex = Mutex()
    var offset: Int = 0

    pub init(bytes: Bytes) { source = ByteView.of(bytes) }

    pub fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        withLock(mutex) {
            val remaining = source.size - offset
            val count = if remaining < destination.size { remaining } else { destination.size }
            match destination.copyFrom(source.slice(offset, offset + count)) {
                Err(error) => ReadResult.Failed(0, Error(error)),
                Ok(_) => {
                    offset += count
                    if offset == source.size { ReadResult.End(count) } else { ReadResult.Data(count) }
                },
            }
        }
    }
}

/// A bounded synchronous writer which borrows a writable range.
pub class BufferWriter {
    val destination: MutableByteView
    val mutex: Mutex = Mutex()
    var offset: Int = 0

    pub init(destination: MutableByteView) { this.destination = destination }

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

pub async fn readExactAsync<R: AsyncReader>(source: R, destination: MutableByteView): Result<Unit, TransferFailure> {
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

pub async fn writeAllAsync<W: AsyncWriter>(sink: W, source: ByteView): Result<Unit, TransferFailure> {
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

pub async fn copyAsync<R: AsyncReader, W: AsyncWriter>(source: R, sink: W, buffer: ByteBuffer = ByteBuffer(65536)): Result<Int, TransferFailure> {
    if buffer.capacity == 0 { return Err(TransferFailure(0, Error("copy requires a nonempty buffer"))) }
    val destination = buffer.writable()
    val view = destination.view()
    var total = 0
    while true {
        val read = await source.readInto(destination)
        val count = checkedRead(read, destination.size)
        if let Err(error) = await writeAllAsync(sink, view.slice(0, count)) { return Err(copyFailure(total, read, error)) }
        total += count
        match read {
            End(_) => { break },
            Failed(_, error) => { return Err(TransferFailure(total, error)) },
            Data(_) => {},
        }
    }
    Ok(total)
}
