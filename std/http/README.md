# std.http 请求、响应与传输

```lyra
import std.http.{listen}
import std.http.{Router}
import std.http.{Request}
import std.http.{Response}

async fn main(): Unit {
    val server = match listen(8080, host: "0.0.0.0") {
        Ok(listener) => listener,
        Err(error) => throw Exception(error.message()),
    }
    val router = Router()
    router.get("/hello/{name}", async (request: Request) => {
        Response.text(200, "你好 " + (request.path("name") ?? ""))
    })
    await router.serve(server)
}
```

`listen(port, host: "127.0.0.1", options: HttpServerOptions())` 返回 `Result<Listener, HttpError>`。`host` 使用数值 IPv4 或 IPv6 地址。对外监听可显式用 `0.0.0.0` 或 `::`。端口 `0` 让系统分配，`port()` 读取实际值。

`serve`、`Router.serve` 和 `serveTransport` 默认在多个执行域处理请求，域数取 `capacity` 和 CPU Worker 池容量的较小值。`HttpServerOptions(handlerParallelism: Some(n))` 为单个监听器设置额外上限，范围为 `1..64`。有效值为 `1` 时在调用方的执行域处理请求。CPU Worker 池容量按可用逻辑 CPU 数选取，也可通过 `LYRA_PARALLEL_WORKERS` 覆盖。多个请求可能同时访问同一个 handler 捕获的状态，共享可变状态需要同步。

`Router.serve(listener, shutdown: …)` 使用 `capacity` 限制同时接手的短请求，默认 4。流式响应首部或 `101` 写出后，短请求名额立即可供下一条请求使用。`maxLongLived` 独立限制在途的流式响应和升级会话，默认 2048，设为 `0` 可禁用。`maxConnections` 限制底层连接数，默认 `2 * capacity + maxLongLived`。Linux 还根据进程的文件描述符软上限收紧该值，并给其他用途预留描述符。先留出最多 `2 * capacity` 条连接供短请求接入，HTTP/1 长会话使用剩余连接。流式或升级名额用尽时，`serve` 和 `Router.serve` 返回 `503` 与 `Retry-After: 1`。手动调用 `request.respond` 会收到 `HttpErrorKind.LongLivedLimit`，此时可改发普通响应。

不用 Router 时，推荐 `await listener.withAccepted<T>(timeoutMs, handler)`，其中 `handler` 的类型为 `(Request) -> Task<T>`：

```lyra
val handled = await server.withAccepted<Unit>(5000, async (request: Request) => {
    match await request.respond(Response.text(200, "ready")) {
        Ok(_) => {},
        Err(error) => throw Exception(error.message()),
    }
})
```

`withAccepted` 在回调及其子任务退出后，等待当前请求释放再结束。成功响应可复用连接，异常、取消或未响应时关闭连接。`await listener.accept(timeoutMs)` 返回裸请求，可显式 `request.claim()`；开始读流式正文或写响应也会认领，调用者仍负责关闭。请求默认在发放 5000ms 后仍未被认领就关闭。两种接收的 `timeoutMs` 控制等待就绪请求，`-1` 无期限，`0` 只取当前就绪项，已登记的手动接收也可能得到客户端解析或握手错误。请求接入后的独立计时见 [`HttpServerOptions`](../../rfc/http-reactor.md#接入超时与背压)。

## 请求、路由、响应

- `target()` 和 `url()` 保留原始路径、查询与转义。`path(name)` 读取路由模板绑定，`pathInt(name)` 区分未绑定、合法整数、非法或越界的值。`queryAll(name)` 保留重复值及出现顺序。
- `peerAddress()` 返回直接 TCP 对端的 `SocketAddress?`，含 IP、端口和适用的 IPv6 作用域。HTTP/1.1、HTTP/2 及 TLS 都可取得地址。反代部署时，其值为转发请求的代理地址，可作为应用验证代理首部的起点。
- `headerFields()` 返回有序的 `Header` 列表，`headerValues(name)` 读取指定字段的原始字节值。字段名按 ASCII 大小写无关匹配。文本便捷入口 `header(name)` 读取单值，缺失为 `Ok(None)`，重复返回 `DuplicateHeader`，非法 UTF-8 返回 `InvalidUtf8`。`headers(name)` 返回能解码为 UTF-8 的同名值。`cookie(name)` 查找 `Cookie` 内的同名项，Cookie 名区分大小写。
- `body()` 提供原始 `Bytes`，保留 NUL 和非 UTF-8 字节；`text()` 显式验证 UTF-8，`json(codec)` 在此基础上按 codec 解码，两者都返回 `Result`。用 `Response.text`、`Response.bytes` 或 `Response.json` 创建响应；`withHeader` 返回带新增字段的独立响应。响应写出时验证字段名和值，`Content-Length`、`Content-Type`、`Connection` 等由库维护。
- `Router.get/post/put/delete/patch/options/head(pattern, handler)` 都调用 `route(method, pattern, handler)`；方法区分大小写。同方法的路径同时匹配时，从左往右比较，首个有区别的段按字面量、`{name}`、`{*name}` 的顺序选择。`{name}` 匹配一个非空段，`{*name}` 只允许出现在末尾。`/assets/{*rest}` 匹配 `/assets/`，此时 `request.pathRest("rest")` 返回空列表。`%2F` 解码后留在原段内。显式 `HEAD` 优先于回退到 `GET`，两者都只发送响应头。
- `Router.mount` 原子安装一批路由，按解码后的路径段建立索引。`mount("/api/{team}", registrations)` 将路由挂载到绝对前缀下，子路由 `/` 挂载为 `/api/{team}/`。同方法同路径形状构成冲突，诊断列出两条路由。外部包可以提供 `RouteRegistration` 列表。注册时可指定 `name`，`router.routes()` 按注册顺序返回元数据，`request.routeInfo()` 返回当前命中的模板和名称。 [HTTP 服务示例](../../examples/http-service/README.md)
- 框架可以用 `routeMatcher(entries)` 建立同样的索引，将路由关联到自己的 handler 或其他值。`matcher.resolve(request)` 返回命中值、未命中或允许的方法。命中后可从 `request` 读取路径参数和路由元数据。
- 路径无匹配时默认返回 `404`，仅方法不符时默认返回 `405` 和 `Allow`。用 `router.notFound(handler)` 和 `router.methodNotAllowed(handler)` 定制响应。后者接收允许的方法，返回 `405` 时 Router 将这些方法写入唯一的 `Allow` 首部。`handler()` 和已启动的 `serve` 持有不可变的路由及回调快照。

`Response.json(user)` 用 `JsonMapped` 的默认 codec 立即生成 `application/json` 响应。模型可用 `#derive(Json, export jsonCodec)` 公开工厂。状态默认为 `200`，也可写 `Response.json(user, code: 201)`。常用标量和元素满足 `JsonMapped` 的列表也可直接传入。需要选用自定义映射时写 `Response.json(value, codec)`。

`Request.mediaType()`、`ClientResponse.mediaType()` 和 `ClientStream.mediaType()` 解析单个 `Content-Type` 字段。`MediaType` 按原顺序保留参数，支持带引号的值和原始字节，并通过 `toHeader()` 生成字段。`SetCookie` 解析或创建单个 `Set-Cookie` 字段。`CookieJar` 逐个保存响应字段，依照域、路径、过期时间、`Secure` 和 `SameSite` 生成下一次请求的 `Cookie`。调用方逐跳传入响应与对应 URL，可用 `allowDomain` 接入公共后缀策略来启用跨子域 cookie。

`request.preconditions(exists, validators)` 按 HTTP 的顺序计算 `If-Match`、`If-Unmodified-Since`、`If-None-Match` 和 `If-Modified-Since`。传入选中表示的 `EntityTag` 和修改时间，根据返回值发 `304`、`412` 或继续处理。确认可以继续后，`request.byteRanges(length, validators)` 结合 `Range` 和 `If-Range` 返回完整、部分或不可满足的结果。部分范围以半开区间表示，可直接从 `ByteView` 选出字节。`ByteRange.contentRange(length)` 可写入单区间 `206`，多个区间由调用方组成 `multipart/byteranges`。不可满足结果附带 `416` 所需的 `Content-Range` 字段。

HTTP/1.1 默认支持 keep-alive，HTTP/1.0 通过 `Connection: keep-alive` 开启。`request.respond(response)` 返回 `Result<Unit, HttpError>`，成功写完后释放当前请求并复用连接，客户端要求关闭、服务停机或达到单连接请求上限时关闭连接。每条请求独立保留自己的正文、首部与路由，完成后的旧 Request 无法关闭或响应下一条请求。

HTTPS 默认通过 ALPN 优先协商 HTTP/2，客户端也可使用 HTTP/1.1。`HttpServerOptions(enableHttp2: false)` 只协商 HTTP/1.1。HTTP/2 同一连接可并发处理多个请求，继续复用 Router、Request 和响应 API。`maxHttp2StreamsPerConnection` 单独限制每条连接的活跃流数，默认 128。一个连接可以同时承载长流和短流，两类处理使用各自的配额。超过协议流容量时返回 `REFUSED_STREAM`，客户端可另行重试。

`HttpServerOptions` 的 `maxBodyBytes` 默认 8 MiB，`maxRequestBytes` 默认 16 MiB，分别限制解码后正文和整条请求的传输字节。目标最多 8 KiB，头部最多 100 项且字段名和值合计最多 32 KiB。`keepAliveTimeoutMs` 默认 5000，控制两条请求之间的空闲时间，设为 0 关闭复用。`maxRequestsPerConnection` 默认 `None`，连接不会因处理过一定数量的请求而主动轮换；设为 `Some(n)` 可在连接处理完 n 个请求后关闭连接，`n` 的范围为 `1..2147483647`。同一连接顺序处理 HTTP/1 请求，管线输入只保留有界读取窗口。

HTTP/2 的大小与截止时间限制分别计入每个流，`maxRequestBytes` 包括该请求的 HEADERS、CONTINUATION 和 DATA 帧。解压后的首部另有 32 KiB 限制，每项计入协议要求的额外 32 字节。达到单连接请求上限或关闭复用时发送 GOAWAY，已接受的请求继续完成。流式上传每流最多缓冲 65535 字节，应用读取后才补回流窗口；暂停某一上传时，其他流仍能推进。

超限回 `413`，格式或头部文本非法回 `400`。HTTP/1.1 必须有且只有一个有效的 `Host`，携带 `Expect` 的请求在读完首部后回 `417`。响应在写前验证失败可改正后重试。TLS 复用同一套请求和生命周期语义，见 [`std.httpTls`](../httpTls/README.md)。

### 流式上传

将监听器设置为 `HttpServerOptions(streamRequestBody: true)`，Router 在首部就绪后即可调用 handler。通过 `await request.readBody()` 逐块消费传输解码后的 `Bytes`，正常读完返回 `Ok(None)`。`bodyReader(request.payload())` 将两种正文模式接入 `std.io` 的异步流算法。

- 分块由传输决定，每次最多 8 KiB；不读取时暂停接收。并发读取返回 `Busy`，取消挂起读取会关闭当前连接并等原生回收。
- `maxBodyBytes` 和 `maxRequestBytes` 依然累计限制整条请求。总请求预算包含应用暂停读取的时间，空闲预算只在等待网络时计时。解码协议错误或超限时库会发错误响应并终止本次传输。
- 读完后可以复用连接。未读完就响应时，本次响应后关闭连接，并在写端关闭后限时排空剩余输入；正在读时尝试发送响应返回 `Busy`。
- `bodyStreaming()` 可查询监听器使用的模式。`body()`、`text()`、`json(codec)` 与宏 `[body]` 使用默认缓冲模式；开启流式上传时由 handler 按需读取和解码。
- `Request.trailers()` 提供 HTTP/1.1 和 HTTP/2 请求尾部字段。缓冲模式在请求交付时可读，流式模式在正文成功读至 EOF 后可读。尾部字段独立于初始首部。

HTTP/2 中，取消读取或 handler 只重置所属流。未读完就响应时先完整写出响应，再用 `RST_STREAM(NO_ERROR)` 停止剩余上传；同一连接的其他请求继续运行。

### 流式响应

```lyra
router.get("/events", async (request: Request) => {
    Response.stream(200, "application/x-ndjson", async (writer: ResponseWriter) => {
        (await writer.write("{\"event\":1}\n".toBytes()))?
        await writer.write("{\"event\":2}\n".toBytes())
    })
})
```

从 `std.http` 导入 `ResponseWriter`。库验证并写完响应头后才调用生产函数。顺序 `await writer.write(bytes)`，每次只借用一个 `Bytes` 分块，等网络传输接收这次写入再继续。也可通过 `AsyncWriter` 将 `std.io.copyAsync` 的输出导向正文。空块不写到线上，并发写入返回 `Busy`。HTTP/1.1 用分块编码，可以在末尾复用连接；HTTP/1.0 用关连接标记正文结束。`HEAD` 不执行生产函数。生产函数中途失败或被取消会停止传输并关闭连接，不再补成功结束标记。生产函数退出后，旧 writer 不能再写入。`Response.body` 以 `ResponseBody.Buffered` 或 `ResponseBody.Streaming` 区分两种正文。

HTTP/2 用 DATA 帧发送正文并受每流和连接窗口约束。窗口不足时只暂停相应写入，应用的 `write()` 等对应密文的原生写回调完成后返回。生产失败、断线或取消重置所属流；正常结束发送 END_STREAM。

`Response.streamWithTrailers` 在 HTTP/1.1 和 HTTP/2 响应头声明尾部字段，生产函数写完正文后返回实际字段。尾部可以保留重复项。字段必须在响应开始前声明，控制消息格式、身份认证或路由的字段不能放入尾部。HTTP/1.1 在最后一个分块之后发送尾部，HTTP/2 通过结束流的 HEADERS 发送。请求取消或正文生产失败时，连接或所属流随传输结束，不发送成功结尾。

### HTTP/1.1 协议升级

用 `request.upgradeRequested(protocol)` 检查对端是否提出指定协议，再按该协议验证握手。`Response.upgrade(protocol, use)` 生成 `101 Switching Protocols`，验证所选协议在客户端提供的首部中，并写入 `Connection` 和 `Upgrade`。其他握手字段通过 `withHeader` 添加。`101` 写完后，`use` 得到一个 `dyn std.net.Transport`，从 HTTP 首部后的第一个字节开始直接双向读写。TLS 在底层继续工作。升级后停止 HTTP 请求读取计时，每次写入仍受 `writeTimeoutMs` 限制。回调及其结构化子任务结束后关闭传输。`Request.waitShutdown()` 可用于发送升级协议的停机通知。

WebSocket 握手和帧读写见 [`std.websocket`](../websocket/README.md)。

## 关闭与断线

`Shutdown.request()` 停止接入并丢弃未认领请求，等待已进入的短请求和长会话最多 `options.graceMs` 毫秒，默认 5000。`await request.waitShutdown()` 和 `await writer.waitShutdown()` 在优雅停机开始时返回 `true`，应用可用剩余时间发结束事件或协议关闭通知。当前请求已经结束或直接关闭时返回 `false`。到期强制关闭余下的传输、取消所属任务，并等待原生工作和清理结束。直接取消服务则跳过宽限期。`Listener` 和 `Request` 的 `close()` 只请求关闭，可重复调用，`await closeAndWait()` 等待资源回收。并发响应只有一个胜者，另一个得到 `Busy` 或 `Closed`。

```lyra
val shutdown = Shutdown()
val serving = spawn router.serve(listener, shutdown: Some(shutdown))
await waitForTerminationSignal()
shutdown.request()
await serving
```

`Shutdown.request()` 可重复调用；该对象用于在异步任务间传递停机信号，不代表操作系统信号处理器。

`await request.waitDisconnect(timeoutMs)` 在对端断线时返回 `true`，超时、本地关闭或当前响应完成返回 `false`。`disconnected()` 读取已经观测到的断线状态。完整请求后的 TCP 半关闭仍可响应。Router 自动取消对端已断线的 handler 及其子任务，手写接收循环可以用一个子任务等待断线并取消 handler。

连接读写、TLS 握手和断线由独立 Reactor 推进，直接 `await`，无需 `parallel` 或 `blocking`。处理函数可以用 `blocking` 调用同步外部系统。

解析器为静态链接的官方 llhttp 9.3.0。开发机首次配置会下载带 SHA-256 校验的**生成版 C 源码**到 `$XDG_CACHE_HOME/lyra/toolchain`（未设置则 `$HOME/.cache/lyra/toolchain`）。以后两个预设及多个工作区共享缓存。离线配置用 `cmake --preset dev -DLYRA_LLHTTP_OFFLINE=ON`；全新离线环境设置 `-DLYRA_LLHTTP_SOURCE_DIR=/path/to/llhttp-release-v9.3.0`。约束使用上游 `release/v9.3.0` 的归档，而不是需要 Node.js 生成 C 的普通源码标签。应用部署不需要 Node.js、动态 llhttp 或编译器。

## 接入自定义监听器

`await serveTransport(listener, handler, options: ..., shutdown: ...)` 接收 `std.net.Listener` 和 `(Request) -> Task<Response>`。可以传入 `std.net.TcpListener`、`std.tls.TlsListener`，或实现 `Listener` 和 `Transport` 的普通包。使用 Router 时传入 `router.handler()`。同一入口负责配额、正文背压、断线取消与优雅停机，传输通过 ALPN 报告 `h2` 时使用 HTTP/2。`Request.peerAddress()` 使用传输的 `remoteAddress()`，自定义传输默认返回 `None`。

## HTTP 客户端

```lyra
import std.http.{ClientStream, HttpClientError, HttpClientOptions, withHttpResponse}

async fn downloadSize(url: String): Result<Int, HttpClientError> {
    await withHttpResponse("GET", url, async (response: ClientStream): Result<Int, HttpClientError> => {
        var size = 0
        while let Some(bytes) = (await response.read())? { size += bytes.size }
        Ok(size)
    }, options: HttpClientOptions(maxResponseBytes: 64 * 1024 * 1024))
}
```

`httpGet` 和 `httpRequest` 读取完整响应后返回 `ClientResponse`。`withHttpResponse` 在最终首部到达后调用消费函数，`ClientStream` 同时提供 `read()` 和 `AsyncReader.readInto()`。提前返回、出错和取消都经过传输清理。HTTP `4xx` 与 `5xx` 是正常响应，连接、证书、超时和传输故障通过 `HttpClientError` 返回。

`exchange(ClientRequest(...), consume, options: ..., transport: ...)` 使用共享的 `Url`、`Header` 和 `Body`。`Body.Stream` 用于流式上传。自定义 `ClientTransport` 负责在 `consume` 及其子任务完成后结束响应。默认传输用 libcurl 连接池，支持 HTTP/1.1、HTTP/2 和显式 HTTP/HTTPS 代理。

- 默认连接超时 5 秒、整次请求超时 30 秒，响应首部与正文共享 8 MiB 字节预算。总超时包括排队、跳转及流式消费暂停。
- 客户端默认关闭跳转。设置 `maxRedirects` 可允许 `GET` 或 `HEAD` 跟随同源跳转。
- HTTPS 校验主机名和证书，默认使用系统信任根。指定 `caPem` 可以选用专用 PEM 信任根。
- 每条响应允许一个挂起的读取，竞争者得到 `Busy`。读完正文后连接可复用，响应作用域结束后的读取返回 `Closed`。
- `ClientResponse.trailers` 保存响应的尾部字段。对流式响应，`ClientStream.trailers()` 在正文成功读至 EOF 后提供快照。尾部字段与初始首部共同计入响应大小限制。

用 `ClientRequest.streamWithTrailers` 声明请求尾部字段。生产函数通过 `AsyncWriter` 写正文，成功时返回尾部字段。实际字段名必须已声明，可保留重复值和原有顺序。部分写入或失败可通过 `writeAllAsync`、`copyAsync` 和 `TransferFailure` 跟踪。生产失败或取消会结束上传，生产作用域退出后 writer 随之关闭。

SDK 自带的 libcurl 对带请求尾部的请求使用 HTTP/1.1 分块编码。自定义 `ClientTransport` 可以用 `request.trailerNames` 和 `await request.writeBody(writer)` 实现所需协议，在正文成功结束后发送返回的尾部字段。传输无法承载尾部时，在发送前返回 `HttpClientErrorKind.Unsupported`。
