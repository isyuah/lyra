# `std.tls`

`connect` 和 `accept` 在任意 `std.net.Transport` 之上协商 TLS 1.2 或 1.3，适用于 TCP 或代理隧道。`TlsConnection` 与底层传输共用读写接口。ALPN 协商结果通过 `negotiatedProtocol()` 读取。

客户端校验 DNS 名或 IP 地址对应的证书身份。默认使用系统信任根，也可传入 PEM 根证书或共享的 `std.crypto.TrustStore`。`TlsIdentity` 可以为客户端提供证书链和私钥，`ClientAuthentication` 控制服务端是否验证、要求客户端证书。已验证连接通过 `peerCertificate()` 读取对端叶证书。

服务端可以按 SNI 精确名称或单个最左侧通配标签选择证书，精确项优先。`TlsListener` 可以把普通的传输监听器适配为 TLS 监听器，并限制每次握手时间。`shutdownWrite()` 发送 TLS `close_notify` 后结束底层写半边。对端提前结束裸传输时，读取报告 `Truncated`。
