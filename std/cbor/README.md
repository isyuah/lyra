# `std.cbor`

`parseCbor(bytes)` 解析一个 RFC 8949 数据项，返回不可变的 `CborValue`。类型包括整数、字节串、UTF-8 文本、数组、映射、标签、浮点数和简单值。非负整数覆盖 `UInt64`。负整数通过 `negativeArgument()` 返回 `n`，数学值是 `-1 - n`，因此能保留 `-2^64`。`integer()` 用于转换到 `Int`。

- 解析接受定长和不定长数据，校验字符串 UTF-8 和映射键的唯一性。映射按源顺序遍历，键和值都可以是任意 CBOR 值。标签的编号和内容原样交给调用方，具体标签的语义由协议或 codec 定义。
- `encodeCbor(value)` 采用定长表示、最短的整数与浮点宽度，以及 RFC 8949 的确定性键排序。浮点负零和 NaN 的有效载荷得以保留。传 `deterministic: false` 可保留映射的键值排列顺序。
- `CborLimits` 默认限制单个数据项最多 16 MiB、1048576 个节点和 128 层嵌套。标签、映射的键和值都计入节点数。`CborError.byteOffset` 是零基字节位置。

`readCbor` 和 `readCborAsync` 使用 `std.io` 的字节流增量解析，读到 EOF 才返回一个完整值。`writeCbor` 和 `writeCborAsync` 分块编码并重试短写，返回已写字节数。通过 `buffer` 可传入非空的调用方暂存区，流由调用方关闭。输入流出错时保留原始 `Error`，输出失败保留 `TransferFailure` 的确认进度和不确定状态。

`CborCodec<T>` 处理业务类型与 `CborValue` 间的映射。内置 codec 可以组合成列表、字符串键映射或嵌套选项。`cborCodecOption` 用空数组表示 `None`，用单元素数组表示 `Some`。类型或范围错误带字段路径。`codec.write(value)` 或 `codec.read(node)` 可与流读写组合，`codec.encode(value)` 和 `codec.decode(bytes)` 提供完整字节编解码。

[RFC 8949](https://www.rfc-editor.org/rfc/rfc8949.html)
