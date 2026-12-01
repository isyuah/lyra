# `std.encoding`

`Hex`, `Base64` 和 `Base32` 实现 `Encoding`，可整块转成文本、从文本解码。`RadixCodec` 还提供 Base32hex、ASCII85、`encodeInto`、`decodeInto`，以及接受 `ByteView` 和 `MutableByteView` 的增量编码器和解码器。

- Hex 输出小写，接受大小写。Base32 和 Base64 使用 RFC 4648 字母表，按配置检查填充与未使用位。Base32 和 Base32hex 接受大写字母表。Base64 可用普通或 URL-safe 字母表。
- ASCII85 使用裸字母表和 `z` 缩写，解码时跳过 ASCII 空白。PEM 通过 `PemBlock` 表示一个有标签的块，支持 LF 和 CRLF，输出以 64 列折行。
- `convert` 返回本次消费与产出的字节数。`outputFull` 为真时，传剩余输入和新输出空间继续，包括输入已全部消费的情况。输入结束后反复调用 `finish`，直到尾块通过校验且 `outputFull` 为假。流式解码可能先交付有效前缀，末尾校验结果由 `finish` 返回。
- `transformStream` 和 `transformStreamAsync` 接受现有 I/O 接口并复用输入输出缓冲区。它们按下游进度推进，返回已写出的字节数。流的关闭由调用方管理。
- `transcode`、`transcodeInto` 和 `transcoder` 支持严格 UTF-8、UTF-16LE/BE 和 UTF-32LE/BE。字节序由调用方指定，BOM 作为 Unicode 标量原样转换。非法与不完整输入通过 `CodecFailure` 报告字节偏移。
- `readUInt`、`writeUInt` 处理 1、2、4 或 8 字节的整数。`readVarUInt`、`writeVarUInt` 使用规范 LEB128，`readVarInt`、`writeVarInt` 在其上使用 zigzag。整数写入的失败保留原缓冲区内容。
