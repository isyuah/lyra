# `std.encoding`

`Hex`, `Base64` 和 `Base32` 实现 `Encoding`，可整块转成文本、从文本解码。`RadixCodec` 还提供 Base32hex、ASCII85、`encodeInto`、`decodeInto`，以及接受 `ByteView` 和 `MutableByteView` 的增量编码器和解码器。

- Hex 输出小写，接受大小写。Base32 和 Base64 使用 RFC 4648 字母表，按配置检查填充与未使用位。Base32 和 Base32hex 接受大写字母表。Base64 可用普通或 URL-safe 字母表。
- ASCII85 使用裸字母表和 `z` 缩写，解码时跳过 ASCII 空白。PEM 通过 `PemBlock` 表示一个有标签的块，支持 LF 和 CRLF，输出以 64 列折行。
- `convert` 返回本次消费与产出的字节数。`outputFull` 为真时，传剩余输入和新输出空间继续，包括输入已全部消费的情况。输入结束后反复调用 `finish`，直到尾块通过校验且 `outputFull` 为假。流式解码可能先交付有效前缀，末尾校验结果由 `finish` 返回。
- `transformStream` 和 `transformStreamAsync` 接受现有 I/O 接口并复用输入输出缓冲区。它们按下游进度推进，返回已写出的字节数。流的关闭由调用方管理。
- `TextEncoding` 支持 UTF-8、UTF-16LE/BE、UTF-32LE/BE、Windows-1252、ISO-8859 的第 1–11 和 13–16 部分，以及 GBK、GB 18030-2022、Shift-JIS、EUC-KR 和 Big5。`encodeText` 和 `decodeText` 在 `String` 与指定编码的字节之间转换。`transcode`、`transcodeInto` 和 `transcoder` 也接受 `TextEncoding`，可以直接转码并复用流缓冲区。
- `detectBom` 读取开头最长的完整 BOM 并返回编码和字节数。转码保留已解码的 BOM，调用方可按返回的字节数跳过它。`CodecFailure` 用源字节偏移区分非法序列、末尾截断和目标编码无法表示的字符。
- `readUInt`、`writeUInt` 处理 1、2、4 或 8 字节的整数。`readVarUInt`、`writeVarUInt` 使用规范 LEB128，`readVarInt`、`writeVarInt` 在其上使用 zigzag。整数写入的失败保留原缓冲区内容。

GBK 使用 Windows CP936 映射。Shift-JIS 使用 JIS X 0201 和 JIS X 0208，ASCII 字节按 ASCII 解码。EUC-KR 使用 KS X 1001，Big5 使用传统 Big5 映射。GB 18030-2022 中被新分配替代的 18 个旧私用区字符会返回 `Unrepresentable`。Windows 和 Linux 随 SDK 使用同一份映射数据。
