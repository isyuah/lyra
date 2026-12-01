# `std.net`

`IpAddress` 和 `IpPrefix` 支持 IPv4、IPv6、网络序字节和 CIDR。`SocketAddress` 用一个数值地址、端口和可选 IPv6 接口编号描述套接字端点。`parseEndpoint` 也接受主机名，`domainToAscii` 和 `domainToUnicode` 执行非过渡模式的 UTS #46 转换并验证 DNS 标签。`interfaceAddresses()` 枚举系统接口与地址前缀。

`dialTcp` 和 `withTcp` 接受地址或主机名。主机名通过可替换的 `Resolver` 取得候选地址，拨号交错尝试 IPv6 和 IPv4。较早地址仍在连接时，默认等待 250 毫秒就开始下一个候选。`TcpDialOptions` 可设置这个间隔。调用方的任务截止时间涵盖解析和所有候选。交付第一个成功连接前，拨号操作等待其他候选关闭。

`TcpConnection` 实现 `Transport`，可以向调用方缓冲区读取、按进度写入、关闭写半边或关闭整个连接。`Transport.remoteAddress()` 可查询直接对端的数值 IP 和端口。TCP 与 TLS 会提供该地址，自定义传输默认返回 `None`。`TcpListener` 实现统一监听接口，可把已接收的资源交给调用方作用域。IPv6 通配监听可显式启用双栈。

`UdpSocket` 保留报文边界及远端地址，接收报告截断。可设置广播、组播发包接口、回环和 TTL，按本地地址或 IPv6 接口编号加入或退出组播。

`queryDns` 查询已配置或显式指定的 DNS 服务，按线序返回类型化记录、TTL 和可能的 CNAME 链。支持 A、AAAA、NS、CNAME、PTR、MX、TXT 和 SRV。TXT 保留每段原始字节。

## 本机进程间通信

Linux 的 `LocalAddress.Unix(pathBytes)` 接收调用方控制的目录中的绝对路径。Windows 的 `LocalAddress.NamedPipe(name)` 接收管道名，使用进程令牌的默认访问权限并拒绝远端客户端。传入另一平台的地址类型会返回 `Unsupported`。监听器拒绝占用中的名称，Linux 关闭时会检查原套接字条目的身份并清理路径。

`dialLocal` 和 `listenLocal` 返回调用方管理的资源。`withLocal` 和 `withLocalListener` 在回调及其子任务收尾后关闭资源。本机连接及监听器与 TCP 共用 `Transport` 和 `Listener`。Unix 套接字支持关闭发送半边，Windows 命名管道对该操作返回 `Unsupported`。Windows 监听器预留一个管道实例，实例已被占用时报告 `Busy`，调用方可按自己的截止时间重试。
