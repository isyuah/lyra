import std.io.{AsyncReader, ByteView, MemoryReader, MutableByteView, ReadResult}
import std.sync.{AtomicInt}

/// A payload can be buffered or supplied by an asynchronous byte stream.
pub enum Body {
    /// Complete payload already present in memory.
    Buffered(Bytes),
    /// Sequential payload read on demand from an asynchronous source.
    Stream(dyn AsyncReader),
}

/// Makes a chunk source available through the common stream contract.
pub class BodyReader {
    val next: () -> Task<Result<Bytes?, Error>>
    val active: AtomicInt = AtomicInt()
    var pending: Bytes = b""
    var offset: Int = 0
    var ended: Bool = false

    /// Adapt a chunk callback. It returns `None` at EOF.
    pub init(next: () -> Task<Result<Bytes?, Error>>) { this.next = next }

    fn busy(): Error { Error(HttpError(HttpErrorKind.Busy, "body.read")) }

    /// Read one chunk or the remainder left by a previous `readInto` call.
    pub async fn readChunk(): Result<Bytes?, Error> {
        if !active.compareExchange(0, 1) { return Err(busy()) }
        defer active.store(0)
        if offset < pending.size {
            val rest = pending.slice(offset..<pending.size)
            pending = b""
            offset = 0
            return Ok(Some(rest))
        }
        if ended { return Ok(None) }
        val value = (await next())?
        if value == None { ended = true }
        Ok(value)
    }

    /// Fill a prefix of the caller's range and retain unconsumed chunk bytes.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        if !active.compareExchange(0, 1) { return ReadResult.Failed(0, busy()) }
        defer active.store(0)
        match await destination.withWriteLease<ReadResult>((view: MutableByteView) => { copyChunk(view) }) {
            Ok(result) => result,
            Err(error) => ReadResult.Failed(0, Error(error)),
        }
    }

    async fn copyChunk(destination: MutableByteView): ReadResult {
        while offset == pending.size && !ended {
            match await next() {
                Err(error) => { return ReadResult.Failed(0, error) },
                Ok(None) => { ended = true },
                Ok(Some(bytes)) => { pending = bytes; offset = 0 },
            }
        }
        if ended { return ReadResult.End(0) }
        val remaining = pending.size - offset
        val count = if destination.size < remaining { destination.size } else { remaining }
        if let Err(error) = destination.copyFrom(ByteView.of(pending).slice(offset, offset + count)) {
            return ReadResult.Failed(0, Error(error))
        }
        offset += count
        if offset == pending.size { pending = b""; offset = 0 }
        ReadResult.Data(count)
    }
}

class BufferedBody {
    val stream: MemoryReader
    init(bytes: Bytes) { stream = MemoryReader(bytes) }
    pub async fn readInto(destination: MutableByteView): ReadResult { stream.readInto(destination) }
}

/// View the payload as an async reader. Buffered payloads get a fresh cursor.
pub fn bodyReader(body: Body): dyn AsyncReader {
    match body { Buffered(bytes) => BufferedBody(bytes) as dyn AsyncReader, Stream(source) => source }
}
