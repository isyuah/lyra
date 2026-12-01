import std.sync.{Mutex, withLock}

/// A synchronous writer that borrows its sink and holds at most `capacity` bytes.
pub class BufferedWriter<W: Writer> {
    /// Failure carrying known write progress and whether the remaining transfer can be retried.
    pub type FlushError = TransferFailure
    val sink: W
    val storage: ByteBuffer
    val mutex: Mutex = Mutex()
    var sent: Int = 0
    var end: Int = 0
    var ambiguous: Error? = None

    /// Allocate a bounded buffer that is flushed when more input needs space.
    pub init(sink: W, capacity: Int = 8192) {
        if capacity <= 0 { throw BoundsError("buffered writer capacity must be positive") }
        this.sink = sink
        this.storage = ByteBuffer(capacity)
    }

    fn drain(): Result<Unit, TransferFailure> {
        if let Some(error) = ambiguous { return Err(TransferFailure(0, error, true)) }
        if let Err(error) = writeAll(sink, storage.view(sent, end)) {
            sent += error.count
            if error.uncertain { ambiguous = Some(error.cause) }
            return Err(error)
        }
        sent = 0
        end = 0
        Ok({})
    }

    /// Make previously accepted bytes available to the downstream writer.
    /// A known short write can be retried. An uncertain transfer disables further writes.
    pub fn flush(): Result<Unit, TransferFailure> { withLock(mutex) { drain() } }

    /// Buffer as much of this input as fits. Failure during a drain leaves this input untouched.
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if source.size == 0 { return Ok(0) }
        withLock(mutex) {
            if end == storage.capacity || ambiguous != None {
                if let Err(error) = drain() { return Err(TransferFailure(0, error.cause)) }
            }
            val count = source.size.min(storage.capacity - end)
            match storage.writable(end, end + count).copyFrom(source.slice(0, count)) {
                Ok(_) => { end += count; Ok(count) },
                Err(error) => Err(TransferFailure(0, Error(error))),
            }
        }
    }
}
