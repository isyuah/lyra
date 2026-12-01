# `std.uuid`

`Uuid.parse` 读取标准 `8-4-4-4-12` 十六进制形式，`toString()` 生成小写文本。`fromBytes`、`fromView`、`bytes`、`writeTo` 交换标准网络字节序中的 16 字节。`jsonCodecUuid()` 将 UUID 映射为该字符串。

`Uuid.v4()` 使用系统安全随机。`Uuid.v5(namespace, name)` 使用标准的 SHA-1 命名算法。`Uuid.v7()` 按 RFC 9562 把 UTC Unix 毫秒和随机数据组合为 ID，`v7At` 允许显式传时间。这些 ID 可按时间前缀排序，同一毫秒内的顺序取决于随机部分。可调用 `version()`、`variant()` 和 `unixMilliseconds()` 检查内容。
