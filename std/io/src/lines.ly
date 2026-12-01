import std.sync.{AtomicInt, Mutex, withLock}

class LineWindow {
    val capacity: Int
    val chunk: ByteBuffer
    val line: GrowingBuffer
    var begin: Int = 0
    var end: Int = 0
    var terminal: ReadResult = ReadResult.Data(0)
    var overflow: Bool = false

    init(maxBytes: Int, bufferSize: Int) {
        if maxBytes < 0 || maxBytes == 9223372036854775807 || bufferSize <= 0 {
            throw BoundsError("invalid line scanner limit or buffer size")
        }
        capacity = maxBytes
        chunk = ByteBuffer(bufferSize)
        line = GrowingBuffer(maxBytes + 1)
    }

    fn received(result: ReadResult): Unit {
        begin = 0
        end = checkedRead(result, chunk.capacity)
        terminal = result
    }

    fn append(source: ByteView): Unit {
        if overflow || source.size == 0 { return }
        val remaining = line.maxBytes - line.size()
        val count = if source.size > remaining { remaining } else { source.size }
        val _ = line.writeSome(source.slice(0, count)).unwrap()
        overflow = count != source.size
    }

    fn complete(delimited: Bool): Result<String?, Error> {
        val tooLong = overflow
        overflow = false
        if tooLong { line.clear(); return Err(Error(IoError(IoErrorKind.LineTooLong, "readLine"))) }
        val bytes = line.snapshot()
        line.clear()
        val content = if delimited && bytes.size > 0 && bytes[bytes.size - 1] == 13 {
            bytes.slice(0..<bytes.size - 1)
        } else { bytes }
        if content.size > capacity { return Err(Error(IoError(IoErrorKind.LineTooLong, "readLine"))) }
        match content.toString() {
            Some(text) => Ok(Some(text)),
            None => Err(Error(IoError(IoErrorKind.InvalidUtf8, "readLine"))),
        }
    }

    fn poll(): Result<String?, Error>? {
        if begin < end {
            val input = chunk.view(begin, end)
            if let Some(newline) = input.indexOf(10).unwrap() {
                append(input.slice(0, newline))
                begin += newline + 1
                return Some(complete(true))
            }
            append(input)
            begin = end
        }
        match terminal {
            Data(_) => None,
            End(_) => Some(if line.size() != 0 || overflow { complete(false) } else { Ok(None) }),
            Failed(_, cause) => {
                terminal = ReadResult.End(0)
                line.clear()
                overflow = false
                Some(Err(cause))
            },
        }
    }
}

/// A bounded UTF-8 line scanner over any synchronous byte stream. It borrows the source.
pub class LineScanner<R: Reader> {
    val source: R
    val window: LineWindow
    val mutex: Mutex = Mutex()

    /// Buffer reads in chunks and limit each line's content to `maxBytes`.
    pub init(source: R, maxBytes: Int = 1048576, bufferSize: Int = 8192) {
        this.source = source
        this.window = LineWindow(maxBytes, bufferSize)
    }

    /// Return the next line without LF or CRLF. Malformed lines are consumed before reporting the error.
    pub fn readLine(): Result<String?, Error> {
        withLock(mutex) {
            var ready = window.poll()
            while ready == None {
                window.received(source.readInto(window.chunk.writable()))
                ready = window.poll()
            }
            ready.unwrap()
        }
    }
}

/// A bounded UTF-8 line scanner over any asynchronous byte stream.
pub class AsyncLineScanner<R: AsyncReader> {
    val source: R
    val window: LineWindow
    val busy: AtomicInt = AtomicInt()

    /// Buffer reads in chunks and limit each line's content to `maxBytes`.
    pub init(source: R, maxBytes: Int = 1048576, bufferSize: Int = 8192) {
        this.source = source
        this.window = LineWindow(maxBytes, bufferSize)
    }

    /// Read the next line. A second in-flight call reports `Busy`.
    pub async fn readLine(): Result<String?, Error> {
        if !busy.compareExchange(0, 1) { return Err(Error(IoError(IoErrorKind.Busy, "readLine"))) }
        defer busy.store(0)
        var ready = window.poll()
        while ready == None {
            window.received(await source.readInto(window.chunk.writable()))
            ready = window.poll()
        }
        ready.unwrap()
    }
}
