import std.sync.{AtomicInt, Mutex, withLock}

class ReadLimit {
    var remaining: Int
    init(limit: Int) {
        if limit < 0 { throw BoundsError("negative read limit") }
        remaining = limit
    }

    fn window(destination: MutableByteView): MutableByteView {
        if remaining < destination.size { destination.slice(0, remaining) } else { destination }
    }

    fn advance(result: ReadResult, capacity: Int): ReadResult {
        val count = checkedRead(result, capacity)
        remaining -= count
        if remaining == 0 {
            if let Data(_) = result { return ReadResult.End(count) }
        }
        result
    }
}

/// A borrowed stream that reports EOF once its byte budget is exhausted.
pub class LimitedReader<R: Reader> {
    val source: R
    val limit: ReadLimit
    val mutex: Mutex = Mutex()
    /// Borrow `source` and expose at most `count` bytes.
    pub init(source: R, count: Int) { this.source = source; limit = ReadLimit(count) }

    /// Read up to the remaining budget, preserving any source failure.
    pub fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        withLock(mutex) {
            val target = limit.window(destination)
            if target.size == 0 { return ReadResult.End(0) }
            limit.advance(source.readInto(target), target.size)
        }
    }
}

/// An asynchronous borrowed stream with a fixed byte budget.
pub class LimitedAsyncReader<R: AsyncReader> {
    val source: R
    val limit: ReadLimit
    val reading: AtomicInt = AtomicInt()
    /// Borrow `source` and expose at most `count` bytes.
    pub init(source: R, count: Int) { this.source = source; limit = ReadLimit(count) }

    /// Wait for a prefix within the remaining budget. A competing nonempty read returns `Busy`.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        if !reading.compareExchange(0, 1) { return readerBusy("LimitedAsyncReader.readInto") }
        defer reading.store(0)
        val target = limit.window(destination)
        if target.size == 0 { return ReadResult.End(0) }
        match await target.withWriteLease<ReadResult>((view: MutableByteView) => { source.readInto(view) }) {
            Ok(result) => limit.advance(result, target.size),
            Err(error) => ReadResult.Failed(0, Error(error)),
        }
    }
}

class ReadWindow {
    val storage: ByteBuffer
    var begin: Int = 0
    var end: Int = 0
    var state: ReadResult = ReadResult.Data(0)

    init(capacity: Int) {
        if capacity <= 0 { throw BoundsError("reader buffer must be nonempty") }
        storage = ByteBuffer(capacity)
    }

    fn needsInput(): Bool { begin == end && (match state { Data(_) => true, _ => false }) }

    fn received(result: ReadResult): Unit {
        begin = 0
        end = checkedRead(result, storage.capacity)
        state = result
    }

    fn read(destination: MutableByteView): ReadResult {
        val available = end - begin
        val count = if destination.size < available { destination.size } else { available }
        if count > 0 {
            if let Err(error) = destination.copyFrom(storage.view(begin, begin + count)) { return ReadResult.Failed(0, Error(error)) }
            begin += count
        }
        if begin < end { return ReadResult.Data(count) }
        match state {
            Data(_) => ReadResult.Data(count),
            End(_) => ReadResult.End(count),
            Failed(_, error) => ReadResult.Failed(count, error),
        }
    }
}

fn readerBusy(operation: String): ReadResult { ReadResult.Failed(0, Error(IoError(IoErrorKind.Busy, operation))) }

/// Buffer a borrowed stream while preserving the original EOF or partial failure.
pub class BufferedReader<R: Reader> {
    val source: R
    val window: ReadWindow
    val mutex: Mutex = Mutex()
    /// Borrow `source` and allocate a reusable buffer of `capacity` bytes.
    pub init(source: R, capacity: Int = 8192) { this.source = source; window = ReadWindow(capacity) }

    /// Drain buffered input before reading from the source again.
    pub fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        withLock(mutex) {
            if window.needsInput() { window.received(source.readInto(window.storage.writable())) }
            window.read(destination)
        }
    }
}

/// An asynchronous borrowed stream that buffers input and preserves its terminal status.
pub class BufferedAsyncReader<R: AsyncReader> {
    val source: R
    val window: ReadWindow
    val reading: AtomicInt = AtomicInt()
    /// Borrow `source` and allocate a reusable buffer of `capacity` bytes.
    pub init(source: R, capacity: Int = 8192) { this.source = source; window = ReadWindow(capacity) }

    /// Drain buffered input before awaiting the source. A competing nonempty read returns `Busy`.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        if !reading.compareExchange(0, 1) { return readerBusy("BufferedAsyncReader.readInto") }
        defer reading.store(0)
        match await destination.withWriteLease<ReadResult>(async (view: MutableByteView): ReadResult => {
            if window.needsInput() { window.received(await source.readInto(window.storage.writable())) }
            window.read(view)
        }) {
            Ok(result) => result,
            Err(error) => ReadResult.Failed(0, Error(error)),
        }
    }
}
