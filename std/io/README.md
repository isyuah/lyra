# std.io：文本、字节和文件句柄

`ByteBuffer(capacity)` 分配固定容量的可变存储。`writable(start, end)` 和 `view(start, end)` 返回半开区间视图，省略区间则取整块。`ByteView.of(bytes)` 借用不可变字节。视图切片共享存储，`snapshot()` 返回可独立保留的 `Bytes`。访问正在被相反方向占用的重叠范围会返回 `Busy`。

`Reader.readInto` 报告 `Data(count)`、`End(count)` 或 `Failed(count, error)`，末尾和错误可以带已读字节。`Writer.writeSome` 报告已写前缀，失败时的 `TransferFailure` 包含已知进度及是否还可能有额外写入。`readExact`、`writeAll` 和 `copy` 处理短读写，`File`、`MemoryReader` 和 `BufferWriter` 可以直接参与。`BlockingReader` 和 `BlockingWriter` 把同步流接入 `readExactAsync`、`writeAllAsync` 和 `copyAsync`。复制借用两端，调用方管理关闭。

普通包可以通过 `ByteView.withReadLease` 和 `MutableByteView.withWriteLease` 在异步操作期间占用传入的区间。回调使用传入的派生视图继续切片或调用另一个流。外部的重叠写入会报告 `Busy`，作用域结束后释放占用。`LimitedReader`、`LimitedAsyncReader` 提供字节预算，`BufferedReader`、`BufferedAsyncReader` 预读并保留源流的 EOF 和部分失败。

`withNativeRange` 在同步 C 回调期间借用同一存储。原生侧使用 SDK 的 `<lyra/string.h>` 访问该区间。`GrowingBuffer` 有总量上限，`BufferedWriter` 复用固定缓冲并在已知写入进度时续传。`stdin()`、`stdout()` 和 `stderr()` 是进程所有的字节流，并可查询 `isTerminal()`。`pipe()` 提供带背压的异步字节管道，其两端独立关闭。

- `readFile(path): Result<String, IoError>` 验证整文件为 UTF-8；`readBytes(path): Result<Bytes, IoError>` 原样读取。空文件成功返回空文本或空字节。
- `writeFile(path, text)`、`writeBytes(path, bytes)` 创建或覆盖文件，返回 `Result<Unit, IoError>`；报错包含写入和关闭失败。`writeError(text)` 原样写入并刷新标准错误，也返回 `Result<Unit, IoError>`。
- `IoError.kind` 区分 `System(code)`、`Closed`、`Busy`、`Invalid`、`InvalidUtf8` 和 `LineTooLong`；`operation` 说明失败的操作，`code()` 仅对 `System` 有值，不保证跨平台相同。调用方可读取 `message()`，或经 `?` 传播到共同 `Error`。
- 文件正文与重定向输出保留内嵌 NUL；文件路径拒绝 NUL。Windows 使用 UTF-16 原生文件路径，Lyra API 仍用 UTF-8。目录、路径和临时文件见 [`std.fs`](../fs/README.md)，命令行参数见 `std.os.args()`。

## 有界读行

`readLine(maxBytes: Int = 1048576): Result<String?, IoError>` 读标准输入。`LineReader.stdin(maxBytes)` 和 `LineReader.fromFile(file, maxBytes)` 创建保存该限制的读取器，随后用 `reader.readLine()` 读取。读取器不接管或复制输入；多个读取器共享标准输入或原 `File` 的当前位置。保存的限制必须为正数。

`Ok(Some(text))` 表示一行，包括空行；`Ok(None)` 表示 EOF。LF 与 CRLF 终止符不计入行长，其他 CR 保留。行长按 UTF-8 字节计；`InvalidUtf8` 和 `LineTooLong` 都会消费完整坏行，下一次读取从新行开始。最后一行可以没有换行。系统读取失败仍是 `Err(System(...))`。

`LineScanner` 和 `AsyncLineScanner` 将同一规则应用到任意 `Reader` 或 `AsyncReader`。`std.jsonl` 在这两种扫描器上解码记录，并提供同步和异步的逐行写入。

## 句柄

- `File.openRead(path)`、`File.openWrite(path)`、`File.openAppend(path)` 都返回 `Result<File, IoError>`。写模式创建或截断；追加模式创建或保留，写入总是追加到末尾。
- `file.read(maxBytes: Int = 65536)` 单次最多读 64 KiB；`Ok(Some(bytes))` 含非空片段，`Ok(None)` 为 EOF。`file.write(bytes)` 可多次调用；`file.flush()` 刷新缓冲，可处理失败。
- `file.seek(offset: Int, origin: SeekOrigin = SeekOrigin.Start): Result<Int, IoError>` 用 64 位字节偏移定位并返回新位置。`Current` 和 `End` 分别从当前位置和末尾开始。追加模式即使定位，下一次写入也仍在末尾。
- `readAt` 和 `writeAt` 使用绝对字节偏移并保留顺序游标。`ReaderAt`、`WriterAt`、`Seeker`、`Flusher` 和 `Syncer` 是可独立实现的能力。`flush` 推送缓冲内容，`sync` 请求宿主持久化文件数据。
- `file.close()` 是同步清理，可用 `defer file.close()`；别名共享关闭，闲置时重复关闭成功。并行操作占用同一文件时返回 `IoErrorKind.Busy`；此时 `close` 抛 `std.io.Busy` 而不关闭，其他关闭失败抛 `std.io.CloseError`。I/O 都是同步的，服务端可以通过 `blocking` 隔离等待。
- `File.withRead(path) { file => ... }`、`File.withWrite(path) { file => ... }` 和 `File.withAppend(path) { file => ... }` 在回调退出时关闭句柄，包括返回 `Err` 或抛异常的路径；异步调用时把整个作用域放进一个 `blocking` 块。

```lyra
import std.io.{File}
import std.io.{IoError}

fn copyFile(source: String, destination: String): Result<Unit, IoError> {
    val input = File.openRead(source)?
    defer input.close()
    val output = File.openWrite(destination)?
    defer output.close()
    while true {
        match input.read()? {
            None => break,
            Some(chunk) => { output.write(chunk)?; },
        }
    }
    output.flush()
}
```
