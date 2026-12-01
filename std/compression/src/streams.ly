import std.io.{AsyncReader, ByteBuffer, ByteView, MutableByteView, ReadResult, Reader}
import std.sync.{AtomicInt, Mutex, withLock}

extern fn lyraCompressionOpen(format: Int, decoding: Bool, level: Int, limit: Int, windowLog: Int): ManagedHandle;
extern fn lyraCompressionOpenStatus(result: ManagedHandle): Int;
extern fn lyraCompressionOpenHandle(result: ManagedHandle): ManagedHandle;
extern fn lyraCompressionOpenCode(result: ManagedHandle): Int;
extern fn lyraCompressionUpdate(codec: ManagedHandle, source: ManagedHandle, destination: ManagedHandle): ManagedHandle;
extern fn lyraCompressionFinish(codec: ManagedHandle, destination: ManagedHandle): ManagedHandle;
extern fn lyraCompressionClose(codec: ManagedHandle): Int;
extern fn lyraCompressionStatus(result: ManagedHandle): Int;
extern fn lyraCompressionCode(result: ManagedHandle): Int;
extern fn lyraCompressionConsumed(result: ManagedHandle): Int;
extern fn lyraCompressionProduced(result: ManagedHandle): Int;

/// Stream framing. `Deflate` is the raw RFC 1951 bit stream.
pub enum CompressionFormat {
    /// Gzip headers, DEFLATE payloads and checksummed trailers.
    Gzip,
    /// RFC 1950 zlib wrapper around a DEFLATE stream.
    Zlib,
    /// RFC 1951 DEFLATE data without a wrapper.
    Deflate,
    /// Zstandard frames as specified in RFC 8878.
    Zstd,
}

fn compressionFormat(format: CompressionFormat): Int {
    match format { Gzip => 0, Zlib => 1, Deflate => 2, Zstd => 3 }
}

/// What the caller should supply on the next step.
pub enum CompressionFlow {
    /// The input range was consumed. Add more input or call `finish` at EOF.
    NeedInput,
    /// Provide output space and resubmit the unconsumed suffix of the input.
    NeedOutput,
    /// The encoder wrote its trailer or the decoder validated the final frame.
    Finished,
}

/// Counts apply to this call's input and destination ranges.
pub struct CompressionProgress(
    /// Input bytes consumed from the beginning of the range.
    pub val consumed: Int,
    /// Bytes initialized in the destination prefix.
    pub val produced: Int,
    /// Whether another input or output range is needed.
    pub val flow: CompressionFlow,
) {}

/// Reasons a compression stream failed to open, advance or finish.
pub enum CompressionErrorKind {
    /// An invalid option or range was supplied.
    Invalid,
    /// The codec or a byte range is currently in use.
    Busy,
    /// The codec is closed.
    Closed,
    /// The framing, compressed data or checksum is malformed.
    InvalidData,
    /// The source ended partway through a frame.
    Truncated,
    /// Decoded data exceeds the total output budget.
    OutputLimit,
    /// The requested Zstandard window exceeds the decoder budget.
    WindowLimit,
    /// The codec library reported an error with a native status code.
    Native(Int),
}

/// A codec failure with any input consumed and output written before detection.
pub struct CompressionFailure(
    /// Why the operation stopped.
    pub val kind: CompressionErrorKind,
    /// Input bytes consumed before the error.
    pub val consumed: Int = 0,
    /// Bytes initialized in the destination prefix before the error.
    pub val produced: Int = 0,
) {
    /// Describe the failure and include any native status code.
    pub fn message(): String {
        match kind {
            Invalid => "invalid compression options",
            Busy => "codec or byte range is in use",
            Closed => "compression stream is closed",
            InvalidData => "invalid compressed data or checksum",
            Truncated => "compressed input ended before its frame was complete",
            OutputLimit => "decompressed data exceeds the output limit",
            WindowLimit => "Zstandard frame exceeds the allowed window size",
            Native(code) => "compression codec failed (native code ${code})",
        }
    }
}

fn compressionProblem(status: Int, code: Int): CompressionErrorKind {
    match status {
        3 => CompressionErrorKind.Invalid, 4 => CompressionErrorKind.Busy, 5 => CompressionErrorKind.Closed,
        6 => CompressionErrorKind.InvalidData, 7 => CompressionErrorKind.Truncated, 8 => CompressionErrorKind.OutputLimit,
        9 => CompressionErrorKind.WindowLimit, _ => CompressionErrorKind.Native(code),
    }
}

fn compressionProgress(result: ManagedHandle): Result<CompressionProgress, CompressionFailure> {
    val status = lyraCompressionStatus(result)
    val consumed = lyraCompressionConsumed(result)
    val produced = lyraCompressionProduced(result)
    if status > 2 { return Err(CompressionFailure(compressionProblem(status, lyraCompressionCode(result)), consumed, produced)) }
    val flow = match status { 0 => CompressionFlow.NeedInput, 1 => CompressionFlow.NeedOutput, _ => CompressionFlow.Finished }
    Ok(CompressionProgress(consumed, produced, flow))
}

/// A single compression or decompression stream using caller-supplied byte ranges.
pub class CompressionTransform {
    val codec: ManagedHandle
    init(codec: ManagedHandle) { this.codec = codec }

    /// The default level is selected by the format. zlib-based formats accept levels 0 through 9 and `-1` for default.
    pub static fn encoder(format: CompressionFormat, level: Int? = None): Result<CompressionTransform, CompressionFailure> {
        val selected = level ?? (if format == CompressionFormat.Zstd { 0 } else { -1 })
        openCompression(format, false, selected, 0, 0)
    }

    /// Gzip members and Zstandard frames can be concatenated. The other formats accept exactly one stream.
    /// `maxWindowLog` caps the Zstandard window at `2^maxWindowLog` bytes.
    pub static fn decoder(format: CompressionFormat, maxOutputBytes: Int = 67108864, maxWindowLog: Int = 27): Result<CompressionTransform, CompressionFailure> {
        openCompression(format, true, 0, maxOutputBytes, maxWindowLog)
    }

    /// Convert a prefix. An empty source can be used to drain output before reading more input.
    pub fn update(source: ByteView, destination: MutableByteView): Result<CompressionProgress, CompressionFailure> {
        compressionProgress(lyraCompressionUpdate(codec, source.nativeHandle(), destination.nativeHandle()))
    }

    /// Finish encoding or verify the stream's end. Repeat with more space while the result is `NeedOutput`.
    pub fn finish(destination: MutableByteView): Result<CompressionProgress, CompressionFailure> {
        compressionProgress(lyraCompressionFinish(codec, destination.nativeHandle()))
    }

    /// Release native state without flushing or validation. Successful close is idempotent.
    pub fn close(): Result<Unit, CompressionFailure> {
        val status = lyraCompressionClose(codec)
        if status == 0 { Ok({}) } else { Err(CompressionFailure(compressionProblem(status, 0))) }
    }
}

fn openCompression(format: CompressionFormat, decoding: Bool, level: Int, limit: Int, windowLog: Int): Result<CompressionTransform, CompressionFailure> {
    val result = lyraCompressionOpen(compressionFormat(format), decoding, level, limit, windowLog)
    val status = lyraCompressionOpenStatus(result)
    if status == 0 { Ok(CompressionTransform(lyraCompressionOpenHandle(result))) }
    else { Err(CompressionFailure(compressionProblem(status, lyraCompressionOpenCode(result)))) }
}

class CompressionWindow(val transform: CompressionTransform, val buffer: ByteBuffer) {
    var nextByte: Int = 0
    var end: Int = 0
    var more: Bool = true
    var finishing: Bool = false
    var last: ReadResult = ReadResult.Data(0)
    var done: ReadResult? = None

    fn receive(result: ReadResult): Unit {
        val count = match result { Data(count) => count, End(count) => count, Failed(count, _) => count }
        if count < 0 || count > buffer.capacity { throw Exception("Reader reported an invalid byte count") }
        if count == 0 { if let Data(_) = result { throw Exception("Reader made no progress") } }
        nextByte = 0
        end = count
        more = count == 0
        last = result
    }

    fn fail(count: Int, cause: Error): ReadResult {
        val _ = transform.close()
        done = Some(ReadResult.Failed(0, cause))
        ReadResult.Failed(count, cause)
    }

    fn close(): Unit {
        val _ = transform.close()
        done = Some(ReadResult.Failed(0, Error(CompressionFailure(CompressionErrorKind.Closed))))
    }

    fn produce(destination: MutableByteView): ReadResult? {
        if let Some(result) = done { return Some(result) }
        while true {
            if more {
                match last {
                    Data(_) => { return None },
                    Failed(_, cause) => { return Some(fail(0, cause)) },
                    End(_) => { finishing = true },
                }
            }
            val step = if finishing { transform.finish(destination) } else { transform.update(buffer.view(nextByte, end), destination) }
            match step {
                Ok(progress) => {
                    nextByte += progress.consumed
                    if progress.flow == CompressionFlow.Finished {
                        done = Some(ReadResult.End(0))
                        return Some(ReadResult.End(progress.produced))
                    }
                    more = progress.flow == CompressionFlow.NeedInput
                    if progress.produced != 0 { return Some(ReadResult.Data(progress.produced)) }
                },
                Err(failure) => {
                    var cause = Error(failure)
                    if let Failed(_, sourceError) = last { cause = cause.withSuppressed(sourceError) }
                    return Some(fail(failure.produced, cause))
                },
            }
        }
        None
    }
}

/// A transformed `Reader` which borrows the source and owns the codec.
pub class CompressionReader<R: Reader> {
    val source: R
    val window: CompressionWindow
    val mutex: Mutex = Mutex()

    /// Wrap the stream with a fresh codec and an optional reusable input buffer.
    pub init(source: R, transform: CompressionTransform, input: ByteBuffer = ByteBuffer(65536)) {
        if input.capacity == 0 { throw BoundsError("compression reader needs a nonempty input buffer") }
        this.source = source
        window = CompressionWindow(transform, input)
    }

    /// Read transformed bytes, reporting output produced before a terminal error.
    pub fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        withLock(mutex) {
            var result = window.produce(destination)
            while result == None {
                window.receive(source.readInto(window.buffer.writable()))
                result = window.produce(destination)
            }
            result.unwrap()
        }
    }

    /// Release the codec. The caller retains ownership of the underlying reader.
    pub fn close(): Unit { withLock(mutex) { window.close() } }
}

/// A transformed `AsyncReader` with at most one in-flight read.
pub class AsyncCompressionReader<R: AsyncReader> {
    val source: R
    val window: CompressionWindow
    val busy: AtomicInt = AtomicInt()

    /// Own a fresh transform, borrowing the source and using a nonempty input buffer.
    pub init(source: R, transform: CompressionTransform, input: ByteBuffer = ByteBuffer(65536)) {
        if input.capacity == 0 { throw BoundsError("compression reader needs a nonempty input buffer") }
        this.source = source
        window = CompressionWindow(transform, input)
    }

    /// Read transformed bytes. Cancellation that interrupts the read closes the transform.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        if !busy.compareExchange(0, 1) { return ReadResult.Failed(0, Error(CompressionFailure(CompressionErrorKind.Busy))) }
        var delivered = false
        defer {
            if !delivered { window.close() }
            busy.store(0)
        }
        var result = window.produce(destination)
        while result == None {
            window.receive(await source.readInto(window.buffer.writable()))
            result = window.produce(destination)
        }
        delivered = true
        result.unwrap()
    }

    /// Release the codec when idle. The caller retains ownership of the underlying reader.
    pub fn close(): Result<Unit, CompressionFailure> {
        if !busy.compareExchange(0, 1) { return Err(CompressionFailure(CompressionErrorKind.Busy)) }
        defer busy.store(0)
        window.close()
        Ok({})
    }
}
