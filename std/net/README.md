# `std.net`

`IpAddress` 和 `IpPrefix` 支持 IPv4、IPv6、网络序字节和 CIDR。`SocketAddress` 用一个数值地址、端口和可选 IPv6 接口编号描述套接字端点。`parseEndpoint` 也接受主机名，`domainToAscii` 和 `domainToUnicode` 执行非过渡模式的 UTS #46 转换并验证 DNS 标签。`interfaceAddresses()` 枚举系统接口与地址前缀。

`dialTcp` 和 `withTcp` 接受地址或主机名。主机名通过可替换的 `Resolver` 取得候选地址，拨号交错尝试 IPv6 和 IPv4。较早地址仍在连接时，默认等待 250 毫秒就开始下一个候选。`TcpDialOptions` 可设置这个间隔。调用方的任务截止时间涵盖解析和所有候选。交付第一个成功连接前，拨号操作等待其他候选关闭。

`TcpConnection` 实现 `Transport`，可以向调用方缓冲区读取、按进度写入、关闭写半边或关闭整个连接。`TcpListener` 实现统一监听接口，可把已接收的资源交给调用方作用域。IPv6 通配监听可显式启用双栈。

`UdpSocket` 保留报文边界及远端地址，接收报告截断。可设置广播、组播发包接口、回环和 TTL，按本地地址或 IPv6 接口编号加入或退出组播。

`queryDns` 查询已配置或显式指定的 DNS 服务，按线序返回类型化记录、TTL 和可能的 CNAME 链。支持 A、AAAA、NS、CNAME、PTR、MX、TXT 和 SRV。TXT 保留每段原始字节。
