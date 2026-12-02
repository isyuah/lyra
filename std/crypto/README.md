# `std.crypto`

密码学运算由 SDK 内的 OpenSSL 3 实现。`secureFill` 和 `secureBytes` 使用 `std.rand` 的系统随机源。

- `hmac` 与 `verifyHmac` 使用 SHA-256、SHA-384 或 SHA-512 的完整标签。`constantTimeEqual` 比较同长度的字节序列。`hmacInto` 写入调用方缓冲区的前缀。
- `hkdf` 提供 RFC 5869 的 Extract-and-Expand，最多生成 255 个摘要长度的输出。`pbkdf2` 和 `scrypt` 由调用方给出参数，后者接受显式内存预算。三者有写入调用方缓冲区的入口。异步代码可以在 `blocking` 中运行昂贵的派生。
- `seal`、`open`、`sealInto`、`openInto` 支持 AES-128-GCM、AES-256-GCM 和 ChaCha20-Poly1305。每条消息使用 12 字节 nonce，输出为密文紧接 16 字节标签。每个密钥下的 nonce 由应用保证唯一。`openInto` 仅在认证成功后写入明文。
- `PrivateKey` 和 `PublicKey` 支持 Ed25519、X25519、RSA 和 NIST P-256/P-384/P-521 曲线。Ed25519 提供原始密钥导入和完整消息签名，X25519 提供密钥协商。用协议约定的 KDF 处理协商结果。`RsaPkcs1Sha256`、`RsaPkcs1Sha384`、`RsaPkcs1Sha512` 分别对应 JWS 的 `RS256`、`RS384`、`RS512`。RSA-PSS 使用与摘要等长的盐和同一摘要的 MGF1。ECDSA 签名使用 DER。
- `fromDer`、`toDer` 和 `toPem` 使用 SPKI 公钥和明文 PKCS#8 私钥。`fromPem` 还接受 PKCS#1 的 `RSA PUBLIC KEY` 和 `RSA PRIVATE KEY`。`fromPkcs1Der`、`toPkcs1Der` 和 `toPkcs1Pem` 提供明确的 PKCS#1 导入或导出入口。应用需保护导出的私钥内容。
- `Certificate` 解析和导出 X.509 证书。`TrustStore` 使用显式受信根和 `CertificateChain` 构建并验证证书链。可选择验证 DNS 或 IP SAN，并注入 Unix 秒数以测试证书有效期。
