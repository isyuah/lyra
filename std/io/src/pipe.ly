import std.sync.{AtomicInt}

class PipeState(val queue: Channel<Bytes>, val chunkBytes: Int) {
    val readClosed: AtomicInt = AtomicInt()
}

/// Read end of a bounded, in-process asynchronous byte pipe.
pub class PipeReader(val state: PipeState) {
    val busy: AtomicInt = AtomicInt()
    var queued: Bytes = b""
    var offset: Int = 0

    /// Read available bytes in order, waiting for the writer when no bytes are ready.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        if state.readClosed.load() != 0 { return readerClosed("PipeReader.readInto") }
        if destination.size == 0 { return ReadResult.Data(0) }
        if !busy.compareExchange(0, 1) { return readerBusy("PipeReader.readInto") }
        defer busy.store(0)
        match await destination.withWriteLease<ReadResult>((target: MutableByteView) => { readLeased(target) }) {
            Ok(result) => result,
            Err(error) => ReadResult.Failed(0, Error(error)),
        }
    }

    async fn readLeased(destination: MutableByteView): ReadResult {
        if offset == queued.size {
            val incoming = await state.queue.receive()
            if state.readClosed.load() != 0 { return readerClosed("PipeReader.readInto") }
            if let Some(bytes) = incoming { queued = bytes; offset = 0 } else { return ReadResult.End(0) }
        }
        val count = (queued.size - offset).min(destination.size)
        val copied = destination.copyFrom(ByteView.of(queued).slice(offset, offset + count))
        if let Err(error) = copied { return ReadResult.Failed(0, Error(error)) }
        offset += count
        ReadResult.Data(count)
    }

    /// Stop reading and release writers waiting for capacity with a closed error.
    pub fn close(): Unit { state.readClosed.store(1); state.queue.close() }
}

fn readerClosed(operation: String): ReadResult { ReadResult.Failed(0, Error(IoError(IoErrorKind.Closed, operation))) }

/// Write end of an in-process byte pipe with bounded in-flight memory.
pub class PipeWriter(val state: PipeState) {
    val busy: AtomicInt = AtomicInt()
    val closing: AtomicInt = AtomicInt()

    /// Send one prefix, awaiting a receiver or a free queue slot.
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if closing.load() != 0 || state.readClosed.load() != 0 { return pipeWriteError(IoErrorKind.Closed) }
        if source.size == 0 { return Ok(0) }
        if !busy.compareExchange(0, 1) { return pipeWriteError(IoErrorKind.Busy) }
        defer busy.store(0)
        val count = source.size.min(state.chunkBytes)
        val content = match source.slice(0, count).snapshot() {
            Ok(bytes) => bytes,
            Err(error) => { return Err(TransferFailure(0, Error(error))) },
        }
        try { await state.queue.send(content); Ok(count) }
        catch error: ChannelClosed { pipeWriteError(IoErrorKind.Closed) }
    }

    /// Finish output. The reader observes EOF once it drains the committed bytes.
    pub fn close(): Unit { closing.store(1); state.queue.close() }
}

fn pipeWriteError(kind: IoErrorKind): Result<Int, TransferFailure> {
    Err(TransferFailure(0, Error(IoError(kind, "PipeWriter.writeSome"))))
}

/// The two independently closeable ends of a bounded asynchronous byte pipe.
pub struct AsyncPipe(
    /// Receives the committed bytes in order.
    pub val reader: PipeReader,
    /// Sends bytes with backpressure.
    pub val writer: PipeWriter,
)

/// Create a pipe with `capacity` waiting chunks. Zero capacity uses direct handoff.
pub fn pipe(capacity: Int = 1, chunkBytes: Int = 8192): AsyncPipe {
    if capacity < 0 || chunkBytes <= 0 { throw BoundsError("invalid byte pipe capacity or chunk size") }
    val state = PipeState(Channel<Bytes>(capacity), chunkBytes)
    AsyncPipe(PipeReader(state), PipeWriter(state))
}
