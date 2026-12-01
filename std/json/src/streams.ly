import std.io.{AsyncReader, AsyncWriter, ByteBuffer, ByteView, MutableByteView, ReadResult, Reader, TransferFailure, Writer, writeAll, writeAllAsync}

extern fn lyraJsonParser(maxBytes: Int): ManagedHandle;
extern fn lyraJsonFeed(parser: ManagedHandle, source: ManagedHandle, finish: Bool): ManagedHandle;
extern fn lyraJsonEncoder(value: ManagedHandle, pretty: Bool, maxBytes: Int): ManagedHandle;
extern fn lyraJsonFill(encoder: ManagedHandle, target: ManagedHandle): Int;
extern fn lyraJsonEncoderStatus(encoder: ManagedHandle): Int;
extern fn lyraJsonEncoderError(encoder: ManagedHandle): String;

fn checkJsonStream(maxBytes: Int, buffer: ByteBuffer): Unit {
    if maxBytes < 1 { throw BoundsError("JSON byte limit must be positive") }
    if buffer.capacity == 0 { throw BoundsError("JSON scratch buffer cannot be empty") }
}

class JsonInput {
    val buffer: ByteBuffer
    val parser: ManagedHandle
    var remaining: Int

    init(maxBytes: Int, buffer: ByteBuffer) {
        checkJsonStream(maxBytes, buffer)
        this.buffer = buffer
        parser = lyraJsonParser(maxBytes)
        remaining = maxBytes
    }

    // One extra byte distinguishes an exact-size document from an over-limit document.
    fn requestSize(): Int { if remaining < buffer.capacity { remaining + 1 } else { buffer.capacity } }
    fn writable(): MutableByteView { buffer.writable(0, requestSize()) }

    fn receive(read: ReadResult): Result<JsonValue,Error>? {
        val count = match read { Data(count) => count, End(count) => count, Failed(count, _) => count }
        if count < 0 || count > requestSize() { throw Exception("Reader reported an invalid byte count") }
        if let Data(0) = read { throw Exception("Reader made no progress") }
        val end = match read { End(_) => true, _ => false }
        val value = lyraJsonFeed(parser, buffer.view(0, count).nativeHandle(), end)
        val kind = lyraJsonKind(value)
        if kind == 8 { return Some(Err(Error(lyraJsonText(value)))) }
        if let Failed(_, error) = read { return Some(Err(error)) }
        if end { return Some(Ok(JsonValue(value, true))) }
        remaining -= count
        None
    }
}

/// 读取一个 UTF-8 JSON 文档，直到源流结束。字节上限包括空白；编码、语法和源流错误通过 `Err` 返回。
/// `buffer` 是调用方可复用的非空暂存区，读取期间由本次调用独占使用。
pub fn readJson<R: Reader>(source: R, maxBytes: Int = 16777216, buffer: ByteBuffer = ByteBuffer(8192)): Result<JsonValue,Error> {
    val input = JsonInput(maxBytes, buffer)
    var result: Result<JsonValue,Error>? = None
    while result == None {
        result = input.receive(source.readInto(input.writable()))
    }
    result.unwrap()
}

/// 异步读取一个 UTF-8 JSON 文档，遵循 `readJson` 的限额和 EOF 规则。
pub async fn readJsonAsync<R: AsyncReader>(source: R, maxBytes: Int = 16777216, buffer: ByteBuffer = ByteBuffer(8192)): Result<JsonValue,Error> {
    val input = JsonInput(maxBytes, buffer)
    var result: Result<JsonValue,Error>? = None
    while result == None {
        result = input.receive(await source.readInto(input.writable()))
    }
    result.unwrap()
}

class JsonOutput {
    val buffer: ByteBuffer
    val encoder: ManagedHandle
    var count: Int = 0

    init(value: JsonValue, pretty: Bool, maxBytes: Int, buffer: ByteBuffer) {
        checkJsonStream(maxBytes, buffer)
        requirePresent(value)
        this.buffer = buffer
        encoder = lyraJsonEncoder(value.handle, pretty, maxBytes)
    }

    fn hasMore(): Bool { lyraJsonEncoderStatus(encoder) == 0 }
    fn next(): ByteView { buffer.view(0, lyraJsonFill(encoder, buffer.writable().nativeHandle())) }

    fn accepted(chunk: ByteView, write: Result<Unit, TransferFailure>): Result<Unit, TransferFailure> {
        match write {
            Ok(_) => { count += chunk.size; Ok({}) },
            Err(failure) => Err(TransferFailure(count + failure.count, failure.cause, failure.uncertain)),
        }
    }

    fn finish(): Result<Int, TransferFailure> {
        if lyraJsonEncoderStatus(encoder) == 1 { Ok(count) }
        else { Err(TransferFailure(count, Error(lyraJsonEncoderError(encoder)))) }
    }
}

/// 将 `JsonValue` 分块写成 UTF-8，返回成功的字节数。失败保留目标流确认写入的前缀和不确定状态。
/// `maxBytes` 限制输出字节数；达到限额后若仍有数据要写，返回带已写字节数的错误。
pub fn writeJson<W: Writer>(sink: W, value: JsonValue, pretty: Bool = false, maxBytes: Int = 16777216, buffer: ByteBuffer = ByteBuffer(8192)): Result<Int,TransferFailure> {
    val output = JsonOutput(value, pretty, maxBytes, buffer)
    while output.hasMore() {
        val chunk = output.next()
        output.accepted(chunk, writeAll(sink, chunk))?
    }
    output.finish()
}

/// 异步写入 `JsonValue`，遵循 `writeJson` 的限额和部分写入规则。
pub async fn writeJsonAsync<W: AsyncWriter>(sink: W, value: JsonValue, pretty: Bool = false, maxBytes: Int = 16777216, buffer: ByteBuffer = ByteBuffer(8192)): Result<Int,TransferFailure> {
    val output = JsonOutput(value, pretty, maxBytes, buffer)
    while output.hasMore() {
        val chunk = output.next()
        output.accepted(chunk, await writeAllAsync(sink, chunk))?
    }
    output.finish()
}
