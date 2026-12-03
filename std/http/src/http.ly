import std.io.{AsyncReader, ByteView, TransferFailure, writeError}
import std.json.{JsonCodec, JsonMapped}
import std.net.{IpAddress, SocketAddress, Transport}
import std.sync.{AtomicInt, Mutex, withLock}
import std.text.{StringBuilder, StringOps}
import std.url.{Url}

extern fn lyraHttpListen(host: String, port: Int, options: ManagedHandle): ManagedHandle;
extern fn lyraHttpOptions(capacity: Int, requestTimeoutMs: Int, idleReadTimeoutMs: Int, writeTimeoutMs: Int, handshakeTimeoutMs: Int, graceMs: Int, claimTimeoutMs: Int, maxBodyBytes: Int, maxRequestBytes: Int, keepAliveTimeoutMs: Int, maxRequestsPerConnection: Int, streamRequestBody: Bool, enableHttp2: Bool, maxLongLived: Int, maxConnections: Int, maxHttp2StreamsPerConnection: Int, handlerParallelism: Int): ManagedHandle;
extern fn lyraHttpStatus(server: ManagedHandle): Int;
extern fn lyraHttpStatusDetail(server: ManagedHandle): String;
extern fn lyraHttpErrorKind(status: Int): Int;
extern fn lyraHttpPort(server: ManagedHandle): Int;
extern fn lyraHttpIncomingLimit(server: ManagedHandle): Int;
extern fn lyraHttpAcceptWindow(server: ManagedHandle, workers: Int): Int;
extern fn lyraHttpServingParallelism(server: ManagedHandle): Int;
extern fn lyraTaskReserveWorkerRange(count: Int): Int;
extern fn lyraTaskSpawnOnWorker(index: Int, task: Task<Unit>): Unit;
extern fn lyraTaskSpawnSibling(task: Task<Unit>): Unit;
extern fn lyraHttpStop(server: ManagedHandle): Unit;
extern fn lyraHttpListenerCloseAsync(server: ManagedHandle): Task<Unit>;
extern fn lyraHttpListenerScopeAsync(server: ManagedHandle): Task<Unit>;
extern fn lyraHttpDrainAsync(server: ManagedHandle): Task<Unit>;
extern fn lyraHttpKeepListener(server: ManagedHandle): Unit;
extern fn lyraHttpAcceptAsync(server: ManagedHandle, timeoutMs: Int, scoped: Bool, reportRejections: Bool): Task<ManagedHandle>;
extern fn lyraHttpAcceptServingAsync(server: ManagedHandle): Task<ManagedHandle>;
extern fn lyraHttpCancelServingOnDisconnect(request: ManagedHandle): Unit;
extern fn lyraHttpRequestStatus(request: ManagedHandle): Int;
extern fn lyraHttpMethod(request: ManagedHandle): String;
extern fn lyraHttpTarget(request: ManagedHandle): String;
extern fn lyraHttpBody(request: ManagedHandle): Bytes;
extern fn lyraHttpBodyStreaming(request: ManagedHandle): Bool;
extern fn lyraHttpReadBodyAsync(request: ManagedHandle): Task<ManagedHandle>;
extern fn lyraHttpBodyReadStatus(result: ManagedHandle): Int;
extern fn lyraHttpBodyReadHasBytes(result: ManagedHandle): Bool;
extern fn lyraHttpBodyReadBytes(result: ManagedHandle): Bytes;
extern fn lyraHttpDisconnected(request: ManagedHandle): Bool;
extern fn lyraHttpWaitDisconnectAsync(request: ManagedHandle, timeoutMs: Int): Task<Int>;
extern fn lyraHttpWaitShutdownAsync(request: ManagedHandle): Task<Int>;
extern fn lyraHttpPeerHost(request: ManagedHandle): String;
extern fn lyraHttpPeerPort(request: ManagedHandle): Int;
extern fn lyraHttpPeerScope(request: ManagedHandle): Int;
extern fn lyraHttpClaim(request: ManagedHandle): Int;
extern fn lyraHttpDrop(request: ManagedHandle): Unit;
extern fn lyraHttpRequestCloseAsync(request: ManagedHandle): Task<Unit>;
extern fn lyraHttpResponseHeaders(count: Int, announcesTrailers: Bool): ManagedHandle;
extern fn lyraHttpResponseHeaderSet(headers: ManagedHandle, index: Int, name: String, value: Bytes): Int;
extern fn lyraHttpResponseTrailerNames(headers: ManagedHandle, names: String): Int;
extern fn lyraHttpRespondAsync(request: ManagedHandle, code: Int, mediaType: String, body: Bytes, headers: ManagedHandle): Task<Int>;
extern fn lyraHttpStartStreamAsync(request: ManagedHandle, code: Int, mediaType: String, headers: ManagedHandle): Task<Int>;
extern fn lyraHttpWriteStreamAsync(request: ManagedHandle, body: Bytes, final: Bool): Task<Int>;
extern fn lyraHttpFinishStreamAsync(request: ManagedHandle, trailers: ManagedHandle): Task<Int>;
extern fn lyraHttpRouteMethodId(method: String): Int;
extern fn lyraHttpRoutePattern(method: String, path: String, origin: String, name: String, named: Bool): ManagedHandle;
extern fn lyraHttpRouteIndexNew(): ManagedHandle;
extern fn lyraHttpRouteIndexGet(index: ManagedHandle, method: Int, pattern: ManagedHandle): Int;
extern fn lyraHttpRouteIndexAdd(index: ManagedHandle, method: Int, pattern: ManagedHandle): Unit;
extern fn lyraHttpRouteFreeze(index: ManagedHandle): ManagedHandle;
extern fn lyraHttpRouteSnapshotSet(snapshot: ManagedHandle, index: Int, pattern: ManagedHandle): Unit;
extern fn lyraHttpRouteDispatch(snapshot: ManagedHandle, request: ManagedHandle): Int;
extern fn lyraHttpRouteAllow(snapshot: ManagedHandle, request: ManagedHandle): String;
extern fn lyraHttpMatchedRoute(request: ManagedHandle): ManagedHandle;
extern fn lyraHttpRouteMethod(route: ManagedHandle): String;
extern fn lyraHttpRoutePath(route: ManagedHandle): String;
extern fn lyraHttpRouteOrigin(route: ManagedHandle): String;
extern fn lyraHttpRouteHasName(route: ManagedHandle): Bool;
extern fn lyraHttpRouteName(route: ManagedHandle): String;
extern fn lyraHttpPathIndex(request: ManagedHandle, name: String): Int;
extern fn lyraHttpPathRestIndex(request: ManagedHandle, name: String): Int;
extern fn lyraHttpPathCount(request: ManagedHandle): Int;
extern fn lyraHttpPathValue(request: ManagedHandle, index: Int): String;
extern fn lyraHttpParseInt(value: String): ManagedHandle;
extern fn lyraHttpIntegerValid(parsed: ManagedHandle): Bool;
extern fn lyraHttpIntegerValue(parsed: ManagedHandle): Int;
extern fn lyraHttpQueryCount(request: ManagedHandle): Int;
extern fn lyraHttpQueryName(request: ManagedHandle, index: Int): String;
extern fn lyraHttpQueryValue(request: ManagedHandle, index: Int): String;
extern fn lyraHttpHeaderCount(request: ManagedHandle): Int;
extern fn lyraHttpHeaderMatches(request: ManagedHandle, index: Int, name: String): Bool;
extern fn lyraHttpHeaderValue(request: ManagedHandle, index: Int): Bytes;
extern fn lyraHttpHeaderName(request: ManagedHandle, index: Int): String;
extern fn lyraHttpRequestTrailerCount(request: ManagedHandle): Int;
extern fn lyraHttpRequestTrailerName(request: ManagedHandle, index: Int): String;
extern fn lyraHttpRequestTrailerValue(request: ManagedHandle, index: Int): Bytes;
extern fn lyraHttpHeaderNameEqual(left: String, right: String): Bool;
extern fn lyraHttpCookie(request: ManagedHandle, name: String): ManagedHandle;
extern fn lyraHttpCookieValue(value: ManagedHandle): String;

/// 服务端监听、传输、解析和请求读取的失败类别。
pub enum HttpErrorKind {
    /// 原生网络操作失败，载荷为系统错误码。
    System(Int),
    /// 入参、取值格式或当前请求模式不符合操作要求。
    Invalid,
    /// 监听器、连接或请求已关闭。
    Closed,
    /// 同一资源正被不兼容的并发操作使用。
    Busy,
    /// 等待请求、读取或写出超过相应时限。
    Timeout,
    /// HTTP 报文不符合协议格式。
    Malformed,
    /// 报文或正文超出配置的体积上限。
    TooLarge,
    /// 需要文本的字段或正文不是有效的 UTF-8。
    InvalidUtf8,
    /// JSON 正文解析失败或不符合指定 codec。
    InvalidJson,
    /// 单值查询遇到同名字段的多次出现；用 `headers` 读取多值。
    DuplicateHeader,
    /// TLS 证书、密钥或监听配置无效。
    TlsConfig,
    /// TLS 握手未成功完成。
    HandshakeFailed,
    /// TLS 握手超过独立限时。
    HandshakeTimeout,
    /// 收到了服务端不支持的 `Expect` 请求头。
    UnsupportedExpectation,
    /// 当前 HTTP 版本或传输不支持请求的操作。
    Unsupported,
    /// 监听器的流式响应或升级会话名额已用完。
    LongLivedLimit,
    /// 借用的正文流读取失败。
    BodySource,
}

/// 服务端操作失败，保留操作名、分类和可选详情。
pub struct HttpError(
    /// 用于决定如何处理失败的错误分类。
    pub val kind: HttpErrorKind,
    /// 失败的操作，如 `accept` 或 `request.readBody`。
    pub val operation: String,
    /// 具体失败说明；为空时，`message()` 根据分类生成说明。
    pub val detail: String = "",
) {
    /// 返回带操作名前缀的可读错误，优先采用 `detail`。
    pub fn message(): String {
        if detail != "" { return operation + ": " + detail }
        operation + ": " + match kind {
            System(code) => "system network error (code ${code})",
            Invalid => "invalid HTTP argument",
            Closed => "HTTP connection or listener is closed",
            Busy => "HTTP connection or listener is in use",
            Timeout => "HTTP operation timed out",
            Malformed => "malformed HTTP message",
            TooLarge => "HTTP message exceeds its size limit",
            InvalidUtf8 => "HTTP text is not UTF-8",
            InvalidJson => "invalid JSON body",
            DuplicateHeader => "HTTP header has multiple values",
            TlsConfig => "invalid TLS configuration",
            HandshakeFailed => "TLS handshake failed",
            HandshakeTimeout => "TLS handshake timed out",
            UnsupportedExpectation => "unsupported HTTP expectation",
            Unsupported => "operation is unavailable on this HTTP connection",
            LongLivedLimit => "long-lived HTTP session limit reached",
            BodySource => "HTTP body source failed",
        }
    }
}

fn httpError(operation: String, status: Int, detail: String = ""): HttpError {
    val kind = match lyraHttpErrorKind(status) {
        1 => HttpErrorKind.Invalid,
        2 => HttpErrorKind.Closed,
        3 => HttpErrorKind.Timeout,
        4 => HttpErrorKind.Malformed,
        5 => HttpErrorKind.TooLarge,
        6 => HttpErrorKind.InvalidUtf8,
        7 => HttpErrorKind.TlsConfig,
        8 => HttpErrorKind.HandshakeFailed,
        9 => HttpErrorKind.HandshakeTimeout,
        10 => HttpErrorKind.Busy,
        11 => HttpErrorKind.UnsupportedExpectation,
        12 => HttpErrorKind.Unsupported,
        13 => HttpErrorKind.LongLivedLimit,
        _ => HttpErrorKind.System(status),
    }
    HttpError(kind, operation, detail)
}

/// 明文与 TLS 监听器共享的并发、体积和超时限制。
pub struct HttpServerOptions(
    /// 同时接手的短请求上限，范围 `1..2147483647`。流式首部或 101 写出后归还名额。
    pub val capacity: Int = 4,
    /// 接入后读取完整请求的总毫秒预算；复用连接从收到新请求的首个字节计时。
    pub val requestTimeoutMs: Int = 30000,
    /// 等待下一个 HTTP 输入字节的空闲上限（毫秒）；`None` 表示不设单独的空闲上限。
    pub val idleReadTimeoutMs: Int? = None,
    /// 一次响应写入的毫秒预算。流式响应和升级传输的每次写入分别计时。
    pub val writeTimeoutMs: Int = 5000,
    /// TLS 握手的独立毫秒预算，不占正文读取预算。
    pub val handshakeTimeoutMs: Int = 5000,
    /// 优雅停机等待已进入的处理器完成的毫秒数，到期后请求取消。
    pub val graceMs: Int = 5000,
    /// 裸 `accept` 返回的请求可以等待被认领的毫秒数。
    pub val claimTimeoutMs: Int = 5000,
    /// 请求正文去掉 HTTP 传输分块后允许的总字节数，不解压内容编码。
    pub val maxBodyBytes: Int = 8388608,
    /// 单个请求允许的传输字节总量，包括首部和正文。
    pub val maxRequestBytes: Int = 16777216,
    /// 复用连接在请求间的空闲毫秒数，`0` 禁止复用。
    pub val keepAliveTimeoutMs: Int = 5000,
    /// 可选的单连接请求数上限，范围为 `1..2147483647`；默认不按请求数轮换连接。
    pub val maxRequestsPerConnection: Int? = None,
    /// 首部就绪后即可处理请求，并通过 `readBody()` 逐块读取正文；默认先缓冲完整正文。
    pub val streamRequestBody: Bool = false,
    /// TLS 监听器用 ALPN 协商 HTTP/2；关闭后仅协商 HTTP/1.1。
    pub val enableHttp2: Bool = true,
    /// 一个监听器同时允许的流式响应及升级会话总数。`0` 禁用这两类长响应。
    pub val maxLongLived: Int = 2048,
    /// 物理连接上限。默认是 `2 * capacity + maxLongLived`，受宿主资源限制。
    /// HTTP/1 长会话使用预留短请求接入额度后的剩余连接数。
    pub val maxConnections: Int? = None,
    /// 单条 HTTP/2 连接可同时承载的流数，包括短请求与长流。
    pub val maxHttp2StreamsPerConnection: Int = 128,
    /// `serve` 处理请求的执行域数上限。默认按 CPU Worker 池和 `capacity` 选取。
    /// `Some(n)` 的范围为 `1..64`。有效值仍受池容量和 `capacity` 限制，`Some(1)` 在调用域处理请求。
    pub val handlerParallelism: Int? = None,
)

fn serverOptions(options: HttpServerOptions): ManagedHandle {
    val idle = match options.idleReadTimeoutMs {
        None => -1,
        Some(milliseconds) => if milliseconds < 1 { 0 } else { milliseconds },
    }
    val maxRequests = match options.maxRequestsPerConnection {
        None => 0,
        Some(requests) => requests,
    }
    val maxConnections = match options.maxConnections { None => 0, Some(count) => if count < 1 { -1 } else { count } }
    val handlerParallelism = match options.handlerParallelism { None => 0, Some(count) => if count < 1 { -1 } else { count } }
    lyraHttpOptions(options.capacity, options.requestTimeoutMs, idle, options.writeTimeoutMs, options.handshakeTimeoutMs,
        options.graceMs, options.claimTimeoutMs, options.maxBodyBytes, options.maxRequestBytes, options.keepAliveTimeoutMs,
        maxRequests, options.streamRequestBody, options.enableHttp2, options.maxLongLived, maxConnections,
        options.maxHttp2StreamsPerConnection, handlerParallelism)
}

fn acceptResult(request: ManagedHandle): Result<Request, HttpError> {
    val status = lyraHttpRequestStatus(request)
    if status == 0 { Ok(Request(request)) } else { Err(httpError("accept", status)) }
}

/// 已绑定的 HTTP 或 HTTPS 监听器，供手动接收请求或交给 `Router.serve`。
pub class Listener {
    val handle: ManagedHandle
    init(handle: ManagedHandle) { this.handle = handle }

    /// 返回实际绑定的端口，亦可用于查询由 `port: 0` 分配的端口。
    pub fn port(): Int { lyraHttpPort(handle) }
    /// 等待就绪请求；`-1` 无期限，`0` 只取当前就绪项。返回裸请求，调用方负责关闭。
    pub async fn accept(timeoutMs: Int = -1): Result<Request, HttpError> {
        acceptResult(await lyraHttpAcceptAsync(handle, timeoutMs, false, true))
    }
    /// 等待并立即认领一个请求，运行回调并在其任务作用域退出后等待请求清理。
    pub async fn withAccepted<T>(timeoutMs: Int, handleRequest: (Request) -> Task<T>): Result<T, HttpError> {
        val request = acceptResult(await lyraHttpAcceptAsync(handle, timeoutMs, true, true))?
        Ok(await handleRequest(request))
    }
    /// 请求停止监听，可重复调用；需要等待资源回收时用 `closeAndWait()`。
    pub fn close(): Unit { lyraHttpStop(handle) }
    /// 请求停止监听并等待原生资源回收。
    pub async fn closeAndWait(): Unit { await lyraHttpListenerCloseAsync(handle) }
}

/// One HTTP header field, with a byte-preserving value.
pub struct Header(
    /// HTTP 字段名，匹配时不区分 ASCII 大小写。
    pub val name: String,
    /// 字段值，不包含名称或冒号。
    pub val value: Bytes
) {
    /// 用 UTF-8 文本构造首部。
    pub static fn text(name: String, value: String): Header { Header(name, value.toBytes()) }
    /// 按 HTTP 的 ASCII 大小写无关规则匹配字段名。
    pub fn matches(name: String): Bool { lyraHttpHeaderNameEqual(this.name, name) }
}

/// 流式响应正文的写入端，应在生产函数作用域内按顺序等待每次写入。
pub class ResponseWriter {
    val sink: (Bytes) -> Task<Result<Unit, HttpError>>
    val shuttingDown: () -> Task<Bool>
    init(sink: (Bytes) -> Task<Result<Unit, HttpError>>, shuttingDown: () -> Task<Bool>) {
        this.sink = sink
        this.shuttingDown = shuttingDown
    }

    /// 用自定义异步接收端构造写入器，适合在传输前串接正文转换。
    pub static fn fromSink(sink: (Bytes) -> Task<Result<Unit, HttpError>>, shutdown: (() -> Task<Bool>)? = None): ResponseWriter {
        val observe = shutdown ?? (async (): Bool => { false })
        ResponseWriter(sink, observe)
    }

    /// 等待优雅停机通知。响应完成或关闭在先时返回 `false`。
    pub async fn waitShutdown(): Bool { await shuttingDown() }

    /// 传递一个原始字节块并等待下游写入。网络写入并发竞争返回 `Busy`，空块不写到线上。
    pub async fn write(content: Bytes): Result<Unit, HttpError> { await sink(content) }

    /// 通过 `AsyncWriter` 接口写入字节区间，错误携带能确认的发送进度。
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if source.size == 0 { return Ok(0) }
        match await source.withReadLease<Result<Int, TransferFailure>>(async (view: ByteView): Result<Int, TransferFailure> => {
            val bytes = view.snapshot().unwrap()
            match await write(bytes) {
                Ok(_) => Ok(bytes.size),
                Err(error) => Err(TransferFailure(0, Error(error), uncertain: error.kind != HttpErrorKind.Busy)),
            }
        }) {
            Ok(result) => result,
            Err(error) => Err(TransferFailure(0, Error(error))),
        }
    }
}

async fn writeResponseChunk(handle: ManagedHandle, content: Bytes): Result<Unit, HttpError> {
    val status = await lyraHttpWriteStreamAsync(handle, content, false)
    if status == 0 { Ok({}) } else { Err(httpError("response.write", status)) }
}

fn responseWriter(handle: ManagedHandle): ResponseWriter {
    ResponseWriter((content: Bytes) => { writeResponseChunk(handle, content) }, () => { waitRequestShutdown(handle) })
}

async fn waitRequestShutdown(handle: ManagedHandle): Bool {
    val status = await lyraHttpWaitShutdownAsync(handle)
    if status < 0 { throw Exception(httpError("request.shutdown", -status).message()) }
    status == 1
}

fn requestPeer(handle: ManagedHandle): SocketAddress? {
    val host = lyraHttpPeerHost(handle)
    if host == "" { return None }
    Some(SocketAddress(IpAddress.parse(host).unwrap(), lyraHttpPeerPort(handle), lyraHttpPeerScope(handle)))
}

/// 响应可以发送正文，也可以切换当前连接的协议。
pub enum ResponseBody {
    /// 要发送的完整正文，已在内存中准备好。
    Buffered(Bytes),
    /// 首部写出后才调用的正文生产函数；`HEAD` 不执行它。
    Streaming((ResponseWriter) -> Task<Result<Unit, HttpError>>),
    /// Stream the body and return its trailing fields at successful completion.
    StreamingWithTrailers(FrozenList<String>, (ResponseWriter) -> Task<Result<FrozenList<Header>, HttpError>>),
    /// 确认 HTTP/1.1 Upgrade 后，将后续双向字节流交给回调。
    Upgraded(String, (dyn Transport) -> Task<Unit>),
}

/// 等待写出的 HTTP 响应；首部与状态会在写出时校验，不会在构造时发送。
pub struct Response(
    /// HTTP 状态码。
    pub val code: Int,
    /// 正文的媒体类型，由传输层写为 `Content-Type`。
    pub val contentType: String,
    /// 缓冲正文、流式生产函数或协议升级回调。
    pub val body: ResponseBody,
    /// 应用附加的只读首部列表；长度与连接管理字段由传输层维护。
    pub val headers: FrozenList<Header> = FrozenList<Header>([])
) {
    /// 以 UTF-8 字符串构造 `text/plain` 响应。
    pub static fn text(code: Int, body: String): Response { Response.bytes(code, "text/plain", body.toBytes()) }
    /// 使用指定媒体类型与完整字节正文构造响应，不做字符解码。
    pub static fn bytes(code: Int, contentType: String, body: Bytes): Response { Response(code, contentType, ResponseBody.Buffered(body)) }
    /// 构造由回调分块输出的响应；头部先发送，`HEAD` 跳过回调。
    pub static fn stream(code: Int, contentType: String, produce: (ResponseWriter) -> Task<Result<Unit, HttpError>>): Response {
        Response(code, contentType, ResponseBody.Streaming(produce))
    }
    /// Advertise trailer field names with the response head and compute their values while streaming the body.
    /// Use HTTP/1.1 or HTTP/2. The producer is skipped for HEAD requests as with `stream`.
    pub static fn streamWithTrailers(code: Int, contentType: String, names: FrozenList<String>,
        produce: (ResponseWriter) -> Task<Result<FrozenList<Header>, HttpError>>): Response {
        Response(code, contentType, ResponseBody.StreamingWithTrailers(names, produce))
    }
    /// 用 `101 Switching Protocols` 接受 HTTP/1.1 协议升级。可用 `withHeader` 添加协议握手字段。
    /// 写出首部后运行 `use`；回调及其结构化子任务退出后关闭传输。
    pub static fn upgrade(protocol: String, use: (dyn Transport) -> Task<Unit>): Response {
        Response(101, "", ResponseBody.Upgraded(protocol, use))
    }
    /// 立即用类型的默认 JSON 映射编码正文，媒体类型为 `application/json`，状态默认 `200`。
    pub static fn json<T: JsonMapped>(value: T, code: Int = 200): Response {
        Response.json(value, T.jsonCodec(), code)
    }
    /// 立即用指定 codec 编码正文，媒体类型为 `application/json`，状态默认 `200`。
    pub static fn json<T>(value: T, codec: JsonCodec<T>, code: Int = 200): Response {
        Response.bytes(code, "application/json", codec.encode(value).toBytes())
    }
    /// 返回追加一项首部的新响应，不覆盖旧值，也不修改原响应。
    pub fn withHeader(name: String, value: String): Response {
        withHeaderBytes(name, value.toBytes())
    }
    /// Return a response with a prepared field appended in order.
    pub fn withHeader(field: Header): Response { withHeaderBytes(field.name, field.value) }
    /// 返回附加一个原始字节首部的响应，保留原有首部顺序。
    pub fn withHeaderBytes(name: String, value: Bytes): Response {
        val fields: List<Header> = []
        for field in headers { fields.add(field) }
        fields.add(Header(name, value))
        Response(code, contentType, body, FrozenList(fields))
    }

    /// Set the sole Allow field on a 405 response using the route match's method list.
    pub fn withAllowedMethods(methods: String): Response {
        if code != 405 { return this }
        val fields: List<Header> = []
        for field in headers {
            if !field.matches("Allow") { fields.add(field) }
        }
        fields.add(Header.text("Allow", methods))
        Response(code, contentType, body, FrozenList(fields))
    }
}

fn outgoingFields(fields: FrozenList<Header>, operation: String, announcesTrailers: Bool = false): Result<ManagedHandle, HttpError> {
    val headers = lyraHttpResponseHeaders(fields.size, announcesTrailers)
    if headers.isNull() { return Err(HttpError(HttpErrorKind.TooLarge, operation)) }
    for index in 0..<fields.size {
        val field = fields[index]
        val status = lyraHttpResponseHeaderSet(headers, index, field.name, field.value)
        if status != 0 { return Err(httpError(operation, status)) }
    }
    Ok(headers)
}

fn announceResponseTrailers(headers: ManagedHandle, names: FrozenList<String>): Result<Unit, HttpError> {
    if names.size == 0 || names.size > 100 { return Err(HttpError(HttpErrorKind.Invalid, "response.trailers", "expected 1 through 100 trailer names")) }
    val list = StringBuilder()
    for index in 0..<names.size {
        val name = names[index]
        if !httpToken(name.toBytes()) { return Err(HttpError(HttpErrorKind.Invalid, "response.trailers", "invalid trailer field name")) }
        if index != 0 { list.append(", ") }
        list.append(name)
    }
    val status = lyraHttpResponseTrailerNames(headers, list.toString())
    if status == 0 { Ok({}) } else { Err(httpError("response.trailers", status)) }
}

/// 一个服务端请求，包含路由绑定、首部、正文和响应生命周期。
pub class Request {
    val handle: ManagedHandle
    val streamed: BodyReader
    val bodyFinished: AtomicInt = AtomicInt()
    init(handle: ManagedHandle) {
        this.handle = handle
        val ended = bodyFinished
        this.streamed = BodyReader(async (): Result<Bytes?, Error> => {
            val chunk = (await readRequestChunk(handle))?
            if chunk == None { ended.store(1) }
            Ok(chunk)
        })
    }

    /// 返回客户端发送的 HTTP 方法。
    pub fn method(): String { lyraHttpMethod(handle) }
    /// 直接传输的数值对端地址，可用于访问日志和可信代理判定。
    pub fn peerAddress(): SocketAddress? { requestPeer(handle) }
    /// 检查请求是否通过 HTTP/1.1 Upgrade 首部提出所选协议。协议自身的握手字段由应用验证。
    pub fn upgradeRequested(protocol: String): Bool { lyraHttpUpgradeRequested(handle, protocol) }
    /// 返回原始请求目标，保留查询串。
    pub fn target(): String { lyraHttpTarget(handle) }
    /// 将原始请求目标解析为 URL，保留路径和查询的转义。
    pub fn url(): Result<Url, HttpError> {
        match Url.parse(target(), originForm: true) { Ok(value) => Ok(value), Err(error) => Err(HttpError(HttpErrorKind.Malformed, "request.url", error.detail)) }
    }
    /// 判断正文是否配置为按需流式读取。
    pub fn bodyStreaming(): Bool { lyraHttpBodyStreaming(handle) }
    /// 返回缓冲模式的完整原始正文；流式模式应调用 `readBody()`，否则抛异常。
    pub fn body(): Bytes {
        if bodyStreaming() { throw Exception("request.body is buffered-only; use await request.readBody()") }
        lyraHttpBody(handle)
    }
    /// 异步读取下一块正文，正常结束为 `Ok(None)`；同一请求的并发读取返回 `Busy`。
    pub async fn readBody(): Result<Bytes?, HttpError> {
        match await streamed.readChunk() {
            Ok(value) => Ok(value),
            Err(error) => Err((error.original as? HttpError).unwrap()),
        }
    }
    /// Obtain the request payload for consumption with the standard I/O algorithms.
    pub fn payload(): Body {
        if !bodyStreaming() { return Body.Buffered(body()) }
        Body.Stream(streamed as dyn AsyncReader)
    }
    /// 将缓冲正文按 UTF-8 解码；非法字节返回 `InvalidUtf8`，流式正文返回 `Invalid`。
    pub fn text(): Result<String, HttpError> {
        if bodyStreaming() { return Err(HttpError(HttpErrorKind.Invalid, "request.text", "use await request.readBody()")) }
        match body().toString() {
            Some(text) => Ok(text),
            None => Err(HttpError(HttpErrorKind.InvalidUtf8, "request.text")),
        }
    }
    /// 读取 `{name}` 绑定的单个路径段；未绑定返回 `None`。
    pub fn path(name: String): String? {
        val index = lyraHttpPathIndex(handle, name)
        if index < 0 { None } else { Some(lyraHttpPathValue(handle, index)) }
    }
    /// 读取 `{*name}` 捕获的解码后路径段，保留原有段边界。未绑定返回 `None`，空后缀返回空列表。
    pub fn pathRest(name: String): FrozenList<String>? {
        val start = lyraHttpPathRestIndex(handle, name)
        if start < 0 { return None }
        val end = lyraHttpPathCount(handle)
        val parts: List<String> = []
        if end != start + 1 || lyraHttpPathValue(handle, start) != "" {
            for index in start..<end { parts.add(lyraHttpPathValue(handle, index)) }
        }
        Some(FrozenList(parts))
    }
    /// 返回 Router 当前绑定的路由。HEAD 回退时返回实际执行的 GET 路由。
    pub fn routeInfo(): RouteInfo? {
        val route = lyraHttpMatchedRoute(handle)
        if route.isNull() { return None }
        val name = if lyraHttpRouteHasName(route) { Some(lyraHttpRouteName(route)) } else { None }
        Some(RouteInfo(lyraHttpRouteMethod(route), lyraHttpRoutePath(route), lyraHttpRouteOrigin(route), name))
    }
    /// 将路径参数解析为 `Int`；未绑定为 `Ok(None)`，非法或越界值返回 `Invalid`。
    pub fn pathInt(name: String): Result<Int?, HttpError> {
        val index = lyraHttpPathIndex(handle, name)
        if index < 0 { return Ok(None) }
        val parsed = lyraHttpParseInt(lyraHttpPathValue(handle, index))
        if lyraHttpIntegerValid(parsed) { Ok(Some(lyraHttpIntegerValue(parsed))) }
        else { Err(HttpError(HttpErrorKind.Invalid, "request.pathInt", "invalid integer path parameter: " + name)) }
    }
    /// 返回同名查询参数的所有值，保留重复项及出现顺序。
    pub fn queryAll(name: String): List<String> {
        val values: List<String> = []
        for index in 0..<lyraHttpQueryCount(handle) {
            if lyraHttpQueryName(handle, index) == name { values.add(lyraHttpQueryValue(handle, index)) }
        }
        values
    }
    /// 按 ASCII 大小写无关匹配单值首部；缺失为 `None`，出现多次为 `DuplicateHeader`。
    pub fn header(name: String): Result<String?, HttpError> {
        var value: String? = None
        for index in 0..<lyraHttpHeaderCount(handle) {
            if lyraHttpHeaderMatches(handle, index, name) {
                if value != None {
                    return Err(HttpError(HttpErrorKind.DuplicateHeader, "request.header", "multiple values for header: " + name))
                }
                match lyraHttpHeaderValue(handle, index).toString() {
                    Some(text) => { value = Some(text.trim()) },
                    None => { return Err(HttpError(HttpErrorKind.InvalidUtf8, "request.header", name)) },
                }
            }
        }
        Ok(value)
    }
    /// 不区分 ASCII 大小写地读取该首部的全部值，按出现顺序返回。
    pub fn headers(name: String): List<String> {
        val values: List<String> = []
        for raw in headerValues(name) {
            if let Some(value) = raw.toString() { values.add(value.trim()) }
        }
        values
    }
    /// 读取所有同名首部的原始字节值，保留出现顺序。
    pub fn headerValues(name: String): List<Bytes> {
        val values: List<Bytes> = []
        for index in 0..<lyraHttpHeaderCount(handle) {
            if lyraHttpHeaderMatches(handle, index, name) { values.add(lyraHttpHeaderValue(handle, index)) }
        }
        values
    }
    /// Read the single Content-Type field as a structured media type.
    pub fn mediaType(): Result<MediaType?, HttpError> { readMediaType(headerValues("Content-Type")) }
    /// Evaluate this request's conditional fields for the selected representation.
    pub fn preconditions(exists: Bool, validators: HttpValidators = HttpValidators()): Result<Preconditions, HttpError> {
        evaluatePreconditions(method(), headerFields(), exists, validators)
    }
    /// Select full or partial content after ordinary preconditions have succeeded.
    pub fn byteRanges(length: Int, validators: HttpValidators = HttpValidators(), maxRanges: Int = 16): Result<ByteRangeSelection, HttpError> {
        selectByteRanges(method(), headerFields(), length, validators, maxRanges)
    }
    /// 返回有序的只读首部快照，保留重复字段及字节值。
    pub fn headerFields(): FrozenList<Header> {
        val fields: List<Header> = []
        for index in 0..<lyraHttpHeaderCount(handle) {
            fields.add(Header(lyraHttpHeaderName(handle, index), lyraHttpHeaderValue(handle, index)))
        }
        FrozenList(fields)
    }
    /// Read incoming trailing fields after a buffered message or successful streaming EOF.
    pub fn trailers(): FrozenList<Header>? {
        if bodyStreaming() && bodyFinished.load() == 0 { return None }
        val count = lyraHttpRequestTrailerCount(handle)
        if count < 0 { return None }
        val fields: List<Header> = []
        for index in 0..<count {
            fields.add(Header(lyraHttpRequestTrailerName(handle, index), lyraHttpRequestTrailerValue(handle, index)))
        }
        Some(FrozenList(fields))
    }
    /// 按区分大小写的 Cookie 名称查找值；找不到时返回 `None`。
    pub fn cookie(name: String): String? {
        val value = lyraHttpCookie(handle, name)
        if value.isNull() { None } else { Some(lyraHttpCookieValue(value)) }
    }
    /// 验证缓冲正文的 UTF-8 并用 codec 解码，JSON 格式或映射失败返回 `InvalidJson`。
    pub fn json<T>(codec: JsonCodec<T>): Result<T, HttpError> {
        val input = text()?
        match codec.decode(input) {
            Ok(value) => Ok(value),
            Err(detail) => Err(HttpError(HttpErrorKind.InvalidJson, "request.json", detail)),
        }
    }
    /// 查询已经观察到的对端断线状态，不等待网络事件。
    pub fn disconnected(): Bool { lyraHttpDisconnected(handle) }
    /// 等待对端断线；断线返回 `true`，超时、本地关闭或响应完成返回 `false`。
    pub async fn waitDisconnect(timeoutMs: Int = -1): Bool {
        val status = await lyraHttpWaitDisconnectAsync(handle, timeoutMs)
        if status < 0 { throw Exception(httpError("request.disconnect", -status).message()) }
        status == 1
    }
    /// 等待监听器开始优雅停机。请求已结束或直接关闭时返回 `false`。
    pub async fn waitShutdown(): Bool { await waitRequestShutdown(handle) }
    /// 认领裸 `accept` 得到的请求，避免等待认领超时；读流或写响应也会认领。
    pub fn claim(): Result<Unit, HttpError> {
        val status = lyraHttpClaim(handle)
        if status == 0 { Ok({}) } else { Err(httpError("request.claim", status)) }
    }
    /// 校验并发送响应，成功后释放请求；并发响应至多一个成功，写前校验失败时可修正重试。
    /// 协议升级会等待传输回调及其子任务结束，并关闭升级后的连接。
    pub async fn respond(response: Response): Result<Unit, HttpError> {
        val announcesTrailers = match response.body { StreamingWithTrailers(_, _) => true, _ => false }
        val headers = outgoingFields(response.headers, "respond", announcesTrailers)?
        val status = match response.body {
            Buffered(content) => await lyraHttpRespondAsync(handle, response.code, response.contentType, content, headers),
            Streaming(produce) => {
                val started = await lyraHttpStartStreamAsync(handle, response.code, response.contentType, headers)
                if started != 0 { return Err(httpError("respond", started)) }
                if method() != "HEAD" {
                    val writer = responseWriter(handle)
                    (await produce(writer))?
                } else { return Ok({}) }
                await lyraHttpWriteStreamAsync(handle, b"", true)
            },
            StreamingWithTrailers(names, produce) => {
                announceResponseTrailers(headers, names)?
                val started = await lyraHttpStartStreamAsync(handle, response.code, response.contentType, headers)
                if started != 0 { return Err(httpError("respond", started)) }
                if method() == "HEAD" { return Ok({}) }
                val writer = responseWriter(handle)
                val fields = (await produce(writer))?
                val trailers = outgoingFields(fields, "response.trailers")?
                return finishStream(await lyraHttpFinishStreamAsync(handle, trailers), "response.trailers")
            },
            Upgraded(protocol, use) => {
                if response.code != 101 { return Err(HttpError(HttpErrorKind.Invalid, "respond", "an upgraded response requires status 101")) }
                return await runUpgrade(handle, protocol, headers, use)
            },
        }
        finishStream(status, "respond")
    }
    /// 请求关闭或放弃当前请求，可重复调用，不会关闭同一连接上的下一条请求。
    pub fn close(): Unit { lyraHttpDrop(handle) }
    /// 关闭当前请求并等待原生回收。
    pub async fn closeAndWait(): Unit { await lyraHttpRequestCloseAsync(handle) }
}

fn finishStream(status: Int, operation: String): Result<Unit, HttpError> {
    if status == 0 { Ok({}) } else { Err(httpError(operation, status)) }
}

async fn readRequestChunk(handle: ManagedHandle): Result<Bytes?, HttpError> {
    val result = await lyraHttpReadBodyAsync(handle)
    val status = lyraHttpBodyReadStatus(result)
    if status != 0 { return Err(httpError("request.readBody", status)) }
    Ok(if lyraHttpBodyReadHasBytes(result) { Some(lyraHttpBodyReadBytes(result)) } else { None })
}

fn listenerResult(handle: ManagedHandle, operation: String): Result<Listener, HttpError> {
    val status = lyraHttpStatus(handle)
    if status == 0 { Ok(Listener(handle)) } else { Err(httpError(operation, status, lyraHttpStatusDetail(handle))) }
}

/// 在数值 IPv4/IPv6 地址上创建明文监听器；默认仅回环监听，端口 `0` 让系统分配。
pub fn listen(port: Int, host: String = "127.0.0.1", options: HttpServerOptions = HttpServerOptions()): Result<Listener, HttpError> {
    listenerResult(lyraHttpListen(host, port, serverOptions(options)), "listen")
}

/// 可由 `Router.mount` 批量安装的一项路由定义。
pub struct RouteRegistration(
    /// 区分大小写的 HTTP 方法，如 `GET`。
    pub val method: String,
    /// 路径模板。`{name}` 捕获一个非空段，终端 `{*name}` 捕获剩余路径段。
    pub val path: String,
    /// 处理匹配请求并返回响应的异步回调。
    pub val handler: (Request) -> Task<Response>,
    /// 用于路由冲突诊断的注册来源说明。
    pub val origin: String = "manual registration",
    /// 可选的应用路由名称，可用于日志与指标。
    pub val name: String? = None
)

/// Router 已挂载路由的只读元数据。
pub struct RouteInfo(
    /// 注册的 HTTP 方法。
    pub val method: String,
    /// 完整路径模板，包含挂载前缀。
    pub val path: String,
    /// 注册来源，用于诊断。
    pub val origin: String,
    /// 应用提供的名称。
    pub val name: String?
)

/// 将 HTTP 方法和路径模板关联到应用值。
pub struct RouteEntry<T>(
    /// 路由的方法、路径模板和元数据。
    pub val info: RouteInfo,
    /// 命中此路由时返回的应用值。
    pub val value: T,
)

/// 请求按路径和方法查找后的结果。
pub enum RouteMatch<T> {
    /// 请求命中了路由，携带其关联值。
    Matched(T),
    /// 请求路径未命中路由。
    NotFound,
    /// 路径命中但方法不匹配，携带用于 `Allow` 首部的逗号分隔方法列表。
    MethodNotAllowed(String),
}

/// 供自行管理请求上下文的框架使用的不可变路由索引。
pub class RouteMatcher<T> {
    val index: ManagedHandle
    val values: FrozenList<T>
    /// 按注册顺序排列的路由元数据。
    pub val routes: FrozenList<RouteInfo>

    init(index: ManagedHandle, values: FrozenList<T>, routes: FrozenList<RouteInfo>) {
        this.index = index
        this.values = values
        this.routes = routes
    }

    /// 查找请求对应的路由。命中后可从请求读取路径参数和路由元数据。
    pub fn resolve(request: Request): RouteMatch<T> {
        val id = lyraHttpRouteDispatch(index, request.handle)
        if id >= 0 { return RouteMatch<T>.Matched(values[id]) }
        if id == -1 { return RouteMatch<T>.NotFound }
        RouteMatch<T>.MethodNotAllowed(lyraHttpRouteAllow(index, request.handle))
    }
}

/// 校验路由条目并构建不可变索引。
pub fn routeMatcher<T>(entries: List<RouteEntry<T>>): RouteMatcher<T> {
    val table = RouteTable<T>()
    table.mount("", entries)
    table.freeze()
}

struct Route<T>(val entry: RouteEntry<T>, val pattern: ManagedHandle)
struct StagedRoute<T>(val method: Int, val route: Route<T>)
type RequestHandler = (Request) -> Task<Response>
struct RouterSnapshot(
    val routes: RouteMatcher<RequestHandler>,
    val missing: RequestHandler?,
    val wrongMethod: ((Request, FrozenList<String>) -> Task<Response>)?
)

fn describeRoute(route: RouteInfo): String { "${route.method} ${route.path} (${route.origin})" }

class RouteTable<T> {
    val definitions: List<Route<T>> = []
    val index: ManagedHandle = lyraHttpRouteIndexNew()
    var snapshot: RouteMatcher<T>? = None

    fn mount(prefix: String, registrations: List<RouteEntry<T>>): Unit {
        val pendingIndex = lyraHttpRouteIndexNew()
        val pending: List<StagedRoute<T>> = []
        for registration in registrations {
            val source = registration.info
            if !source.path.startsWith("/") {
                throw Exception("invalid HTTP route: " + describeRoute(source))
            }
            val path = if prefix == "" { source.path } else { prefix + source.path }
            val info = RouteInfo(source.method, path, source.origin, source.name)
            val method = lyraHttpRouteMethodId(info.method)
            if method == -1 { throw Exception("unsupported HTTP method: " + describeRoute(info)) }
            val pattern = lyraHttpRoutePattern(info.method, info.path, info.origin, info.name ?? "", info.name != None)
            if pattern.isNull() { throw Exception("invalid HTTP route: " + describeRoute(info)) }
            val previous = lyraHttpRouteIndexGet(index, method, pattern)
            val duplicate = if previous != -1 { Some(definitions[previous]) } else {
                val staged = lyraHttpRouteIndexGet(pendingIndex, method, pattern)
                if staged == -1 { None } else { Some(pending[staged].route) }
            }
            if let Some(existing) = duplicate {
                throw Exception("conflicting HTTP routes: " + describeRoute(existing.entry.info) + " and " + describeRoute(info))
            }
            lyraHttpRouteIndexAdd(pendingIndex, method, pattern)
            pending.add(StagedRoute(method, Route(RouteEntry(info, registration.value), pattern)))
        }

        for staged in pending {
            lyraHttpRouteIndexAdd(index, staged.method, staged.route.pattern)
            definitions.add(staged.route)
        }
        snapshot = None
    }

    fn freeze(): RouteMatcher<T> {
        if let Some(published) = snapshot { return published }
        val native = lyraHttpRouteFreeze(index)
        val info: List<RouteInfo> = []
        val values: List<T> = []
        for route in definitions {
            lyraHttpRouteSnapshotSet(native, info.size, route.pattern)
            info.add(route.entry.info)
            values.add(route.entry.value)
        }
        val published = RouteMatcher<T>(native, FrozenList(values), FrozenList(info))
        snapshot = Some(published)
        published
    }
}

/// 异步任务间共享的优雅停机信号，可传给 `Router.serve`。
pub class Shutdown {
    val signal: Channel<Unit> = Channel<Unit>(1)
    /// 通知服务停止接入，给已认领请求留出宽限期；可重复调用。
    pub fn request(): Unit { signal.close() }
    async fn wait(): Unit { val _ = await signal.receive() }
}

/// 按方法与路径分派请求。路径不匹配返回 `404`，仅方法不匹配返回 `405` 和 `Allow`。
pub class Router {
    val mutex: Mutex = Mutex()
    val table: RouteTable<RequestHandler> = RouteTable<RequestHandler>()
    var missing: ((Request) -> Task<Response>)? = None
    var wrongMethod: ((Request, FrozenList<String>) -> Task<Response>)? = None

    /// 注册 `GET` 路由；没有显式 `HEAD` 路由时也可用于处理 HEAD 请求。
    pub fn get(pattern: String, handler: (Request) -> Task<Response>): Unit { route("GET", pattern, handler) }
    /// 为路径模板注册 `POST` 处理器。
    pub fn post(pattern: String, handler: (Request) -> Task<Response>): Unit { route("POST", pattern, handler) }
    /// 为路径模板注册 `PUT` 处理器。
    pub fn put(pattern: String, handler: (Request) -> Task<Response>): Unit { route("PUT", pattern, handler) }
    /// 为路径模板注册 `DELETE` 处理器。
    pub fn delete(pattern: String, handler: (Request) -> Task<Response>): Unit { route("DELETE", pattern, handler) }
    /// 为路径模板注册 `PATCH` 处理器。
    pub fn patch(pattern: String, handler: (Request) -> Task<Response>): Unit { route("PATCH", pattern, handler) }
    /// 为路径模板注册显式 `OPTIONS` 处理器。
    pub fn options(pattern: String, handler: (Request) -> Task<Response>): Unit { route("OPTIONS", pattern, handler) }
    /// 注册优先于 `GET` 回退的 `HEAD` 路由；只发送响应首部。
    pub fn head(pattern: String, handler: (Request) -> Task<Response>): Unit { route("HEAD", pattern, handler) }

    /// 注册一项指定方法和路径模板的路由；同方法相同形状的路径会报告冲突。
    pub fn route(method: String, pattern: String, handler: (Request) -> Task<Response>): Unit {
        mount([RouteRegistration(method, pattern, handler)])
    }

    /// 原子安装一批路由，任一项无效或冲突则整批不提交；已启动的服务继续使用旧快照。
    pub fn mount(registrations: List<RouteRegistration>): Unit { mount("/", registrations) }

    /// 在绝对路径前缀下原子挂载一批路由。前缀可含单段参数，`/` 保留各模板原样。
    pub fn mount(prefix: String, registrations: List<RouteRegistration>): Unit {
        if !prefix.startsWith("/") { throw Exception("invalid HTTP route prefix: " + prefix) }
        if registrations.size == 0 { return }
        val base = if prefix.endsWith("/") { prefix.substring(0, prefix.size - 1) } else { prefix }
        val entries: List<RouteEntry<RequestHandler>> = []
        for registration in registrations {
            val info = RouteInfo(registration.method, registration.path, registration.origin, registration.name)
            entries.add(RouteEntry(info, registration.handler))
        }
        withLock(mutex) { table.mount(base, entries) }
    }

    /// 返回当前路由按注册顺序排列的元数据快照。
    pub fn routes(): FrozenList<RouteInfo> { withLock(mutex) { table.freeze().routes } }

    /// 自定义路径无匹配时的响应。随后取得的 handler 和启动的服务使用此回调。
    pub fn notFound(handler: (Request) -> Task<Response>): Unit {
        withLock(mutex) { missing = Some(handler) }
    }

    /// 自定义方法不匹配时的响应，回调收到允许的方法。返回 405 时 Router 写入唯一的 `Allow`。
    pub fn methodNotAllowed(handler: (Request, FrozenList<String>) -> Task<Response>): Unit {
        withLock(mutex) { wrongMethod = Some(handler) }
    }

    /// 接管监听器，按启动时的路由快照和容量处理请求，断线时取消对应处理任务。
    /// 处理函数可以跨执行域并行运行，共享可变状态需要同步。
    /// 传入 `Shutdown` 可在宽限期内排空请求；直接取消服务会跳过宽限期。
    pub async fn serve(listener: Listener, shutdown: Shutdown? = None): Unit {
        await serveRequests(listener, handler(), shutdown)
    }

    /// 将当前路由及 404/405 回调冻结为一个普通的 HTTP handler。
    pub fn handler(): (Request) -> Task<Response> {
        val snapshot = withLock(mutex) { RouterSnapshot(table.freeze(), missing, wrongMethod) }
        (request: Request) => { dispatch(request, snapshot) }
    }
}

/// 使用异步处理函数服务请求，按监听器配置的并行度和容量调度。
pub async fn serve(listener: Listener, handler: (Request) -> Task<Response>, shutdown: Shutdown? = None): Unit {
    await serveRequests(listener, handler, shutdown)
}

async fn serveRequests(listener: Listener, handler: (Request) -> Task<Response>, shutdown: Shutdown?): Unit {
    lyraHttpKeepListener(listener.handle)
    taskGroup {
        val serving = spawn serveDomains(listener, handler)
        if let Some(stop) = shutdown {
            val stopping = spawn drainOnShutdown(listener, stop, serving)
            if let Failed(error) = awaitOutcome(serving) { throw error }
            stopping.cancel()
        } else { await serving }
        await lyraHttpListenerScopeAsync(listener.handle)
    };
}

async fn dispatch(request: Request, snapshot: RouterSnapshot): Response {
    val methods = match snapshot.routes.resolve(request) {
        Matched(handler) => return await handler(request),
        NotFound => {
            if let Some(handle) = snapshot.missing { return await handle(request) }
            return Response.text(404, "not found")
        },
        MethodNotAllowed(allow) => allow,
    }
    val response = if let Some(handle) = snapshot.wrongMethod {
        await handle(request, FrozenList(methods.split(", ")))
    } else { Response.text(405, "method not allowed") }
    response.withAllowedMethods(methods)
}

async fn serveDomains(listener: Listener, handle: (Request) -> Task<Response>): Unit {
    val workers = lyraHttpServingParallelism(listener.handle)
    val window = lyraHttpAcceptWindow(listener.handle, workers)
    if workers == 1 {
        await serveSlots(listener, handle, window)
        return
    }

    val first = lyraTaskReserveWorkerRange(workers)
    for index in 0..<workers {
        val slots = window / workers + (if index < window % workers { 1 } else { 0 })
        lyraTaskSpawnOnWorker(first + index, serveSlots(listener, handle, slots))
    }
}

async fn serveSlots(listener: Listener, handle: (Request) -> Task<Response>, window: Int): Unit {
    for slot in 0..<window { spawn serveRequest(listener, handle); }
}

async fn serveRequest(listener: Listener, handler: (Request) -> Task<Response>): Unit {
    val request = match acceptResult(await lyraHttpAcceptServingAsync(listener.handle)) {
        Ok(value) => value,
        Err(error) => {
            if error.kind == HttpErrorKind.Closed { return }
            throw Exception(error.message())
        },
    }
    // Refill the accept slot as a sibling so the new task belongs to the serving scope.
    lyraTaskSpawnSibling(serveRequest(listener, handler))
    lyraHttpCancelServingOnDisconnect(request.handle)
    val response = try { await handler(request) } catch {
        val _ = writeError("HTTP handler raised an exception\n")
        Response.text(500, "internal server error")
    }
    if request.disconnected() { return }
    val sent = try { await request.respond(response) } catch {
        val _ = writeError("HTTP response producer raised an exception\n")
        return
    }
    if let Err(error) = sent {
        if error.kind == HttpErrorKind.LongLivedLimit {
            val _ = await request.respond(Response.text(503, "long-lived HTTP session limit reached").withHeader("Retry-After", "1"))
            return
        }
        val _ = writeError("HTTP response failed: ${error.message()}\n")
        if error.kind == HttpErrorKind.Invalid || error.kind == HttpErrorKind.TooLarge {
            val _ = await request.respond(Response.text(500, "internal server error"))
        }
    }
}

async fn drainOnShutdown(listener: Listener, stop: Shutdown, serving: Task<Unit>): Unit {
    await stop.wait()
    await lyraHttpDrainAsync(listener.handle)
    serving.cancel()
}
