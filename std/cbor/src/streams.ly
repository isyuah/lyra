import std.io.{AsyncReader, AsyncWriter, ByteBuffer, ByteView, MutableByteView, ReadResult, Reader, TransferFailure, Writer, writeAll, writeAllAsync}

extern fn lyraCborDecoder(maxBytes: Int, maxItems: Int, maxDepth: Int): ManagedHandle;
extern fn lyraCborFeed(decoder: ManagedHandle, data: ManagedHandle, finish: Bool): ManagedHandle;
extern fn lyraCborEncoder(value: ManagedHandle, maxBytes: Int, maxItems: Int, maxDepth: Int, deterministic: Bool): ManagedHandle;
extern fn lyraCborFill(encoder: ManagedHandle, target: ManagedHandle): Int;
extern fn lyraCborEncoderState(encoder: ManagedHandle): Int;
extern fn lyraCborEncoderError(encoder: ManagedHandle): ManagedHandle;

fn checkBuffer(buffer: ByteBuffer): Unit {
    if buffer.capacity == 0 { throw BoundsError("CBOR scratch buffer cannot be empty") }
}

class CborInput {
    val scratch: ByteBuffer
    val decoder: ManagedHandle
    var remaining: Int

    init(limits: CborLimits, scratch: ByteBuffer) {
        checkLimits(limits)
        checkBuffer(scratch)
        this.scratch = scratch
        decoder = lyraCborDecoder(limits.maxBytes, limits.maxItems, limits.maxDepth)
        remaining = limits.maxBytes
    }

    fn capacity(): Int { if remaining < scratch.capacity { remaining + 1 } else { scratch.capacity } }
    fn buffer(): MutableByteView { scratch.writable(0, capacity()) }

    fn receive(read: ReadResult): Result<CborValue,Error>? {
        val count = match read { Data(n) => n, End(n) => n, Failed(n, _) => n }
        if count < 0 || count > capacity() { throw Exception("Reader reported an invalid byte count") }
        if let Data(0) = read { throw Exception("Reader made no progress") }
        val end = match read { End(_) => true, _ => false }
        val value = lyraCborFeed(decoder, scratch.view(0, count).nativeHandle(), end)
        if lyraCborKind(value) == 10 { return Some(Err(Error(failure(value)))) }
        if let Failed(_, error) = read { return Some(Err(error)) }
        if end { return Some(Ok(CborValue(value))) }
        remaining -= count
        None
    }
}

/// 从同步流分块解析单个数据项并检查 EOF，独占借用调用方提供的非空 `buffer`。
pub fn readCbor<R: Reader>(source: R, limits: CborLimits = CborLimits(), buffer: ByteBuffer = ByteBuffer(8192)): Result<CborValue,Error> {
    val input = CborInput(limits, buffer)
    var result: Result<CborValue,Error>? = None
    while result == None { result = input.receive(source.readInto(input.buffer())) }
    result.unwrap()
}

/// 从异步字节流分块解析单个 CBOR 数据项。
pub async fn readCborAsync<R: AsyncReader>(source: R, limits: CborLimits = CborLimits(), buffer: ByteBuffer = ByteBuffer(8192)): Result<CborValue,Error> {
    val input = CborInput(limits, buffer)
    var result: Result<CborValue,Error>? = None
    while result == None { result = input.receive(await source.readInto(input.buffer())) }
    result.unwrap()
}

class CborOutput {
    val scratch: ByteBuffer
    val encoder: ManagedHandle
    var count: Int = 0

    init(value: CborValue, limits: CborLimits, deterministic: Bool, scratch: ByteBuffer) {
        checkLimits(limits)
        checkBuffer(scratch)
        this.scratch = scratch
        encoder = lyraCborEncoder(value.handle, limits.maxBytes, limits.maxItems, limits.maxDepth, deterministic)
    }

    fn hasMore(): Bool { lyraCborEncoderState(encoder) == 0 }
    fn next(): ByteView { scratch.view(0, lyraCborFill(encoder, scratch.writable().nativeHandle())) }

    fn delivered(chunk: ByteView, status: Result<Unit,TransferFailure>): Result<Unit,TransferFailure> {
        match status {
            Ok(_) => { count += chunk.size; Ok({}) },
            Err(error) => Err(TransferFailure(count + error.count, error.cause, error.uncertain)),
        }
    }

    fn finish(): Result<Int,TransferFailure> {
        if lyraCborEncoderState(encoder) == 1 { Ok(count) }
        else { Err(TransferFailure(count, Error(failure(lyraCborEncoderError(encoder))))) }
    }
}

/// 增量写入一个 CBOR 数据项，返回总字节数。失败保留目标确认写入的字节数和不确定状态。
pub fn writeCbor<W: Writer>(sink: W, value: CborValue, limits: CborLimits = CborLimits(), deterministic: Bool = true,
                            buffer: ByteBuffer = ByteBuffer(8192)): Result<Int,TransferFailure> {
    val output = CborOutput(value, limits, deterministic, buffer)
    while output.hasMore() {
        val chunk = output.next()
        output.delivered(chunk, writeAll(sink, chunk))?
    }
    output.finish()
}

/// 异步写入一个 CBOR 数据项，保留短写和部分失败语义。
pub async fn writeCborAsync<W: AsyncWriter>(sink: W, value: CborValue, limits: CborLimits = CborLimits(), deterministic: Bool = true,
                                           buffer: ByteBuffer = ByteBuffer(8192)): Result<Int,TransferFailure> {
    val output = CborOutput(value, limits, deterministic, buffer)
    while output.hasMore() {
        val chunk = output.next()
        output.delivered(chunk, await writeAllAsync(sink, chunk))?
    }
    output.finish()
}
