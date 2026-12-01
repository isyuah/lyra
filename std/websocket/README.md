# std.websocket

`acceptWebSocket(request, use, subprotocol, maxFrameBytes)` 验证 HTTP/1.1 的版本 13 握手，返回可交给 `std.http` 的 `101` 响应。握手要求 `GET`、Upgrade 首部、合法的 `Host` 以及能解码为 16 字节的规范 Base64 密钥。应用在接受前决定是否信任请求的 `Origin`。`subprotocol` 默认为 `None`，指定时必须与客户端提出的一个协议完全匹配。遇到 `UnsupportedVersion` 可返回 `426` 并附上 `Sec-WebSocket-Version: 13`。

HTTP 首部写出后，`use` 会拿到服务器角色的 `WebSocket`。回调及其结构化子任务结束时，HTTP 作用域关闭底层传输。`webSocketClientKey()` 生成新的客户端密钥，`webSocketAcceptValue(key)` 计算客户端应从服务器收到的 `Sec-WebSocket-Accept`。在调用者完成握手后，可用 `WebSocket(transport, WebSocketRole.Client)` 处理客户端帧。

`readFrame()` 返回一个解掩码后的 `WebSocketFrame`。帧边界处的传输 EOF 返回 `Ok(None)`，帧中断开返回 `Truncated`。`writeFrame(frame)` 发送一帧，客户端每帧使用从系统随机源生成的掩码。读写各允许一个在途操作，默认每帧最多 `16 MiB`。部分传输失败或取消后，对应方向关闭，避免继续读写已经失去边界的帧流。

HTTP 监听器进入优雅停机后，`acceptWebSocket` 停止接受应用的新写入，并在宽限期内等待正在发送的帧写完。若写入方向仍可用且应用尚未发送 Close，会尝试发送 `1001 Going Away`，随后取消回调并关闭传输。宽限期耗尽时，监听器强制关闭传输并取消回调。

帧接口验证掩码方向、保留位、操作码、规范化的长度字段、控制帧以及 Close 状态和原因。应用负责按 `Continuation` 和 `final` 组装分片、验证完整分片文本的 UTF-8 及消息大小、回复 Ping，并完成 Close 握手。`close()` 关闭字节传输。需要发送 Close 时，先调用 `writeFrame`。
