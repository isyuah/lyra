import std.io.{AsyncLineScanner, AsyncReader, AsyncWriter, ByteView, IoError, IoErrorKind, LineReader, LineScanner, Reader, TransferFailure, Writer, writeAll, writeAllAsync}
import std.json.{JsonCodec}

/// 单条记录的失败原因；与无法继续读流的 I/O 错误分开。
pub enum JsonlErrorKind {
    /// 行内容不是有效 UTF-8。
    InvalidUtf8,
    /// 此行超出输入读取器的字节上限。
    LineTooLong,
    /// 解码器拒绝该行，载荷为返回的诊断文本。
    Decode(String),
}

/// 某一行未能解码的结构化错误，不阻止读取下一行。
pub struct JsonlError(
    /// 用于区分行编码、行长和解码问题的分类。
    pub val kind: JsonlErrorKind
) {
    /// 返回适合日志或终端显示的失败详情，不含行号。
    pub fn message(): String {
        match kind {
            InvalidUtf8 => "input is not UTF-8",
            LineTooLong => "line exceeds its byte limit",
            Decode(detail) => detail,
        }
    }
}

/// 一条带物理行号的 JSONL 解码结果。
pub struct JsonlRow<T>(
    /// 从 `1` 开始的物理行号，空行与坏行也计数。
    pub val lineNumber: Int,
    /// 解码成功的值或这一行自身的错误。
    pub val value: Result<T, JsonlError>
)

/// 逐行借用 `LineReader` 解码，不缓存输入文件，也不接管其生命周期。
pub class JsonlReader<T>(val input: LineReader, val decode: (String) -> Result<T,String>, var lineNumber: Int = 0) {
    fn record(value: Result<T, JsonlError>): Result<JsonlRow<T>?, IoError> {
        lineNumber += 1
        Ok(Some(JsonlRow(lineNumber, value)))
    }

    /// 返回下一物理行，空行也交给解码器。EOF 为 `Ok(None)`；坏行作为 `row.value`，读流失败作为外层 `Err`。
    pub fn next(): Result<JsonlRow<T>?, IoError> {
        match input.readLine() {
            Ok(None) => Ok(None),
            Ok(Some(line)) => match decode(line) {
                Ok(value) => record(Ok(value)),
                Err(detail) => record(Err(JsonlError(JsonlErrorKind.Decode(detail)))),
            },
            Err(problem) => match problem.kind {
                IoErrorKind.InvalidUtf8 => record(Err(JsonlError(JsonlErrorKind.InvalidUtf8))),
                IoErrorKind.LineTooLong => record(Err(JsonlError(JsonlErrorKind.LineTooLong))),
                _ => Err(problem),
            },
        }
    }
}

/// 创建使用自定义解码函数的读取器，每次给解码函数传入不含换行符的一行。
pub fn jsonlReader<T>(input: LineReader, decode: (String) -> Result<T,String>): JsonlReader<T> {
    JsonlReader(input, decode)
}

/// 使用同一个 JSON codec 解码每行独立的 JSON 值。
pub fn jsonlReader<T>(input: LineReader, codec: JsonCodec<T>): JsonlReader<T> {
    JsonlReader<T>(input, (line) => { codec.decode(line) })
}

class RowDecoder<T>(val codec: JsonCodec<T>) {
    var lineNumber: Int = 0

    fn next(line: Result<String?, Error>): Result<JsonlRow<T>?, Error> {
        val item: Result<T, JsonlError> = match line {
            Ok(None) => { return Ok(None) },
            Ok(Some(text)) => match codec.decode(text) {
                Ok(value) => Ok(value),
                Err(detail) => Err(JsonlError(JsonlErrorKind.Decode(detail))),
            },
            Err(error) => match error.original as? IoError {
                Some(problem) => match problem.kind {
                    IoErrorKind.InvalidUtf8 => Err(JsonlError(JsonlErrorKind.InvalidUtf8)),
                    IoErrorKind.LineTooLong => Err(JsonlError(JsonlErrorKind.LineTooLong)),
                    _ => { return Err(error) },
                },
                None => { return Err(error) },
            },
        }
        lineNumber += 1
        Ok(Some(JsonlRow(lineNumber, item)))
    }
}

/// Decode one JSON value per line from any synchronous byte reader.
pub class JsonlStream<R: Reader, T> {
    val input: LineScanner<R>
    val decoder: RowDecoder<T>

    /// Borrow a byte source and bound the size of each physical record.
    pub init(source: R, codec: JsonCodec<T>, maxLineBytes: Int = 1048576) {
        input = LineScanner<R>(source, maxLineBytes)
        decoder = RowDecoder<T>(codec)
    }

    /// Read the next record, preserving malformed records and transport failures separately.
    pub fn next(): Result<JsonlRow<T>?, Error> { decoder.next(input.readLine()) }
}

/// Decode one JSON value per line from any asynchronous byte reader.
pub class AsyncJsonlStream<R: AsyncReader, T> {
    val input: AsyncLineScanner<R>
    val decoder: RowDecoder<T>

    /// Borrow an asynchronous byte source and bound each physical record.
    pub init(source: R, codec: JsonCodec<T>, maxLineBytes: Int = 1048576) {
        input = AsyncLineScanner<R>(source, maxLineBytes)
        decoder = RowDecoder<T>(codec)
    }

    /// Read the next record, preserving malformed records and transport failures separately.
    pub async fn next(): Result<JsonlRow<T>?, Error> { decoder.next(await input.readLine()) }
}

fn encodedLine<T>(codec: JsonCodec<T>, value: T, maxBytes: Int): Result<Bytes, TransferFailure> {
    val text = codec.encode(value)
    if text.byteSize > maxBytes { return Err(TransferFailure(0, Error(IoError(IoErrorKind.LimitExceeded, "writeJsonl")))) }
    val bytes = text.toBytes()
    if (ByteView.of(bytes).indexOf(10).unwrap() != None) || (ByteView.of(bytes).indexOf(13).unwrap() != None) {
        return Err(TransferFailure(0, Error(IoError(IoErrorKind.Invalid, "writeJsonl"))))
    }
    Ok(bytes + b"\n")
}

/// Encode and write a single JSONL record ending in LF.
pub fn writeJsonl<W: Writer, T>(sink: W, codec: JsonCodec<T>, value: T, maxLineBytes: Int = 1048576): Result<Unit, TransferFailure> {
    writeAll(sink, ByteView.of(encodedLine(codec, value, maxLineBytes)?))
}

/// Encode and write one record to an asynchronous sink, including its LF terminator.
pub async fn writeJsonlAsync<W: AsyncWriter, T>(sink: W, codec: JsonCodec<T>, value: T, maxLineBytes: Int = 1048576): Result<Unit, TransferFailure> {
    await writeAllAsync(sink, ByteView.of(encodedLine(codec, value, maxLineBytes)?))
}
