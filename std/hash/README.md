# `std.hash`

`digest(algorithm, bytes)` 可计算一块数据的摘要。`hasher(algorithm)` 创建增量 `Hasher`，支持 SHA-2、SHA-3、BLAKE2s-256 和 BLAKE2b-512。`Sha256()` 和 `sha256(bytes)` 是 SHA-256 的便捷入口。

- `Hasher` 和 `Checksum` 满足 `Digest` 与 `std.io.Writer`，可直接交给 `copy` 从文件、内存或自定义流更新状态。
- `digest()` 返回不可变快照。`digestInto(destination)` 将同一快照写进调用方的视图，剩余空间保持原样。取快照后仍可继续写入。`reset()` 清除已有输入并保留算法。
- `checksum` 与 `Checksum` 提供 CRC-32/ISO-HDLC、CRC-32C、CRC-64/ECMA-182、Adler-32、零种子 XXH64。`value()` 返回数值，`digest()` 返回同值的大端字节。仅使用校验和的应用无需链接 OpenSSL。
- `legacyMd5()`、`legacySha1()` 用于已有协议和标识符。应用可用 `std.crypto` 中的 HMAC、签名或 AEAD 验证来源与完整性。
