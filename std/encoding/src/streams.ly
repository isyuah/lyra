import std.io.{AsyncReader, AsyncWriter, ByteBuffer, ByteView, MutableByteView, ReadResult, Reader, TransferFailure, Writer, writeAll, writeAllAsync}

fn transformReadSize(read: ReadResult, capacity: Int): Int {
    val size = match read { Data(count) => count, End(count) => count, Failed(count, _) => count }
    if size < 0 || size > capacity { throw Exception("Reader reported an invalid byte count") }
    if let Data(0) = read { throw Exception("Reader made no progress") }
    size
}

fn transformWriteFailure(total: Int, failure: TransferFailure, conversion: Result<CodecProgress, CodecFailure>, read: ReadResult): TransferFailure {
    val cause = match conversion { Ok(_) => failure.cause, Err(error) => failure.cause.withSuppressed(Error(error)) }
    val combined = match read { Failed(_, error) => cause.withSuppressed(error), _ => cause }
    TransferFailure(total + failure.count, combined, failure.uncertain)
}

fn transformFailure(total: Int, failure: CodecFailure, read: ReadResult): TransferFailure {
    val cause = Error(failure)
    val combined = match read { Failed(_, error) => cause.withSuppressed(error), _ => cause }
    TransferFailure(total, combined)
}

/// Convert bytes between borrowed streams. Returns the number of encoded or decoded bytes written.
/// On input failure, available valid output is written and the converter is not finalized.
pub fn transformStream<R: Reader, W: Writer>(converter: CodecTransform, source: R, sink: W,
    input: ByteBuffer = ByteBuffer(32768), output: ByteBuffer = ByteBuffer(32768)): Result<Int, TransferFailure> {
    if input.capacity == 0 || output.capacity == 0 { return Err(TransferFailure(0, Error("transformStream requires nonempty buffers"))) }
    val from = input.writable()
    val to = output.writable()
    var total = 0
    while true {
        val read = source.readInto(from)
        val size = transformReadSize(read, from.size)
        var offset = 0
        while true {
            val conversion = converter.convert(from.view().slice(offset, size), to)
            val produced = match conversion { Ok(step) => step.produced, Err(error) => error.produced }
            if let Err(failure) = writeAll(sink, to.view().slice(0, produced)) {
                return Err(transformWriteFailure(total, failure, conversion, read))
            }
            total += produced
            match conversion {
                Err(failure) => { return Err(transformFailure(total, failure, read)) },
                Ok(step) => {
                    offset += step.consumed
                    if !step.outputFull { break }
                },
            }
        }
        match read { End(_) => { break }, Failed(_, error) => { return Err(TransferFailure(total, error)) }, Data(_) => {} }
    }
    var finished = false
    while !finished {
        val result = converter.finish(to)
        val count = match result { Ok(step) => step.produced, Err(error) => error.produced }
        if let Err(error) = writeAll(sink, to.view().slice(0, count)) {
            return Err(transformWriteFailure(total, error, result, ReadResult.End(0)))
        }
        total += count
        match result {
            Ok(step) => { finished = !step.outputFull },
            Err(error) => { return Err(TransferFailure(total, Error(error))) },
        }
    }
    Ok(total)
}

/// Asynchronous conversion with reusable input/output storage and downstream backpressure.
pub async fn transformStreamAsync<R: AsyncReader, W: AsyncWriter>(converter: CodecTransform, source: R, sink: W,
    input: ByteBuffer = ByteBuffer(32768), output: ByteBuffer = ByteBuffer(32768)): Result<Int, TransferFailure> {
    if input.capacity == 0 || output.capacity == 0 { return Err(TransferFailure(0, Error("transformStreamAsync requires nonempty buffers"))) }
    val result = await input.writable().withWriteLease<Result<Int, TransferFailure>>(async (from: MutableByteView): Result<Int, TransferFailure> => {
        val writing = await output.writable().withWriteLease<Result<Int, TransferFailure>>((to: MutableByteView) => {
            transformLeased(converter, source, sink, from, to)
        })
        match writing { Ok(value) => value, Err(error) => Err(TransferFailure(0, Error(error))) }
    })
    match result { Ok(value) => value, Err(error) => Err(TransferFailure(0, Error(error))) }
}

async fn transformLeased<R: AsyncReader, W: AsyncWriter>(converter: CodecTransform, source: R, sink: W,
    from: MutableByteView, to: MutableByteView): Result<Int, TransferFailure> {
    var total = 0
    while true {
        val read = await source.readInto(from)
        val size = transformReadSize(read, from.size)
        var offset = 0
        while true {
            val conversion = converter.convert(from.view().slice(offset, size), to)
            val produced = match conversion { Ok(step) => step.produced, Err(error) => error.produced }
            if let Err(failure) = await writeAllAsync(sink, to.view().slice(0, produced)) {
                return Err(transformWriteFailure(total, failure, conversion, read))
            }
            total += produced
            match conversion {
                Err(failure) => { return Err(transformFailure(total, failure, read)) },
                Ok(step) => {
                    offset += step.consumed
                    if !step.outputFull { break }
                },
            }
        }
        match read { End(_) => { break }, Failed(_, error) => { return Err(TransferFailure(total, error)) }, Data(_) => {} }
    }
    var finished = false
    while !finished {
        val result = converter.finish(to)
        val count = match result { Ok(step) => step.produced, Err(error) => error.produced }
        if let Err(error) = await writeAllAsync(sink, to.view().slice(0, count)) {
            return Err(transformWriteFailure(total, error, result, ReadResult.End(0)))
        }
        total += count
        match result {
            Ok(step) => { finished = !step.outputFull },
            Err(error) => { return Err(TransferFailure(total, Error(error))) },
        }
    }
    Ok(total)
}
