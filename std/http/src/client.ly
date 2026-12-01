import std.io.{AsyncReader, AsyncWriter, ByteBuffer, ByteView, IoError, IoErrorKind, MutableByteView, ReadResult, TransferFailure, copyAsync, readAllAsync, writeAllAsync}
import std.sync.{AtomicInt, Locked}
import std.task.{ResourceScope, withResources}
import std.text.{StringBuilder}
import std.url.{Url}

extern fn lyraHttpClientPrepare(method: String, url: String, target: String, body: Bytes, proxy: String, caPem: Bytes, trailerNames: String,
    connectTimeoutMs: Int, timeoutMs: Int, maxResponseBytes: Int, maxRedirects: Int,
    hasBody: Bool, hasProxy: Bool, hasCa: Bool, streamed: Bool, count: Int): ManagedHandle;
extern fn lyraHttpClientSetHeader(request: ManagedHandle, index: Int, name: String, value: Bytes): Unit;
extern fn lyraHttpClientAllowedTrailerName(name: String): Bool;
extern fn lyraHttpClientOpenAsync(request: ManagedHandle): Task<ManagedHandle>;
extern fn lyraHttpClientReadAsync(response: ManagedHandle): Task<ManagedHandle>;
extern fn lyraHttpClientCloseAsync(response: ManagedHandle): Task<ManagedHandle>;
extern fn lyraHttpClientUploadAsync(request: ManagedHandle, data: Bytes, eof: Bool): Task<Int>;
extern fn lyraHttpClientHasBody(response: ManagedHandle): Bool;
extern fn lyraHttpClientErrorKind(response: ManagedHandle): Int;
extern fn lyraHttpClientErrorCode(response: ManagedHandle): Int;
extern fn lyraHttpClientStatus(response: ManagedHandle): Int;
extern fn lyraHttpClientHeaderCount(response: ManagedHandle): Int;
extern fn lyraHttpClientHeaderName(response: ManagedHandle, index: Int): String;
extern fn lyraHttpClientHeaderValue(response: ManagedHandle, index: Int): Bytes;
extern fn lyraHttpClientBody(response: ManagedHandle): Bytes;

/// 客户端请求或读取流的失败类别；HTTP `4xx` 和 `5xx` 本身仍是正常响应。
pub enum HttpClientErrorKind {
    /// 方法、URL、首部、正文或请求选项不合法。
    InvalidRequest,
    /// 连接、请求或响应读取超过时限。
    TimedOut,
    /// 响应首部和正文用完了累计字节预算。
    TooLarge,
    /// 已跟随的跳转次数达到允许上限。
    TooManyRedirects,
    /// 跳转不符合客户端的重定向策略，例如目标不再同源。
    RedirectRejected,
    /// TLS 连接或证书、主机名校验失败。
    Tls,
    /// 底层网络传输失败，可读取原生错误码。
    Network,
    /// 底层传输被取消；调用方的任务取消仍遵循 `Task` 的取消规则。
    Cancelled,
    /// 请求容量耗尽，或同一响应流已有挂起读取。
    Busy,
    /// 流已关闭或已经离开消费作用域。
    Closed,
    /// The request's body producer failed.
    Body,
    /// A custom transport violated the response consumption contract.
    InvalidResponse,
    /// The selected transport or HTTP version cannot send request trailers.
    Unsupported,
}

/// 结构化的客户端操作错误，不携带目标或代理 URL。
pub struct HttpClientError(
    /// 可用于区分重试、配置错误或资源限制的分类。
    pub val kind: HttpClientErrorKind,
    /// 原生传输错误码；没有原生错误码时可以为 `0`。
    pub val code: Int,
    /// 流式请求正文产生的原始错误，可读取其中保留的具体错误类型。
    pub val cause: Error? = None,
    /// Confirmed byte progress and uncertainty reported by a failed body producer or I/O operation.
    pub val transfer: TransferFailure? = None,
) {
    /// 生成人类可读的错误详情，不打印请求地址。
    pub fn message(): String {
        match kind {
            InvalidRequest => "invalid HTTP method, URL, header, body, or request option",
            TimedOut => "HTTP request timed out",
            TooLarge => "HTTP response exceeded its byte limit",
            TooManyRedirects => "HTTP request exceeded its redirect limit",
            RedirectRejected => "HTTP redirect rejected",
            Tls => "HTTP TLS connection or certificate verification failed",
            Network => "HTTP transfer failed (native code ${code})",
            Cancelled => "HTTP request cancelled",
            Busy => "HTTP client request capacity reached",
            Closed => "HTTP response stream is closed",
            Body => (cause ?? Error("request body failed")).message,
            InvalidResponse => "invalid response from HTTP client transport",
            Unsupported => "HTTP transport does not support request trailers",
        }
    }
}

/// 控制连接、总时限、重定向和 TLS 信任的客户端配置。
pub struct HttpClientOptions(
    /// 建立连接的毫秒上限，须为正数。
    pub val connectTimeoutMs: Int = 5000,
    /// 整次请求的毫秒上限，包含排队、跳转和流式消费暂停的时间。
    pub val timeoutMs: Int = 30000,
    /// 整次请求允许的累计响应字节数，包含首部和正文。
    pub val maxResponseBytes: Int = 8388608,
    /// 默认 `0` 不跟随跳转；可设为 `1`–`20` 让 GET/HEAD 跟随同源跳转。
    pub val maxRedirects: Int = 0,
    /// 可选 HTTP/HTTPS 代理地址；未设置时不从环境变量自动获取代理。
    pub val proxy: String? = None,
    /// 可选的 PEM 信任根；未设置时用系统信任根，仍验证主机名。
    pub val caPem: Bytes? = None,
)

fn firstHeader(headers: FrozenList<Header>, name: String): Bytes? {
    for field in headers {
        if field.matches(name) { return Some(field.value) }
    }
    None
}

fn matchingHeaders(headers: FrozenList<Header>, name: String): List<Bytes> {
    val values: List<Bytes> = []
    for field in headers {
        if field.matches(name) { values.add(field.value) }
    }
    values
}

/// 已完整接收的响应快照，不需要继续读取连接。
pub struct ClientResponse(
    /// 最终响应的 HTTP 状态码。
    pub val status: Int,
    /// 按收到的顺序保存首部，包括同名的重复字段。
    pub val headers: FrozenList<Header>,
    /// 已接收的完整正文，不做文本解码。
    pub val body: Bytes,
    /// Additional fields received at the end of the body, separate from the response head.
    pub val trailers: FrozenList<Header> = FrozenList<Header>([]),
) {
    /// 按 ASCII 大小写无关匹配返回首个同名值；未出现时返回 `None`。
    pub fn header(name: String): Bytes? { firstHeader(headers, name) }
    /// 按响应中的顺序返回所有同名值，不把它们合并。
    pub fn headerValues(name: String): List<Bytes> { matchingHeaders(headers, name) }
    /// Read the single Content-Type field as a structured media type.
    pub fn mediaType(): Result<MediaType?, HttpError> { readMediaType(headerValues("Content-Type")) }
    /// 用 UTF-8 解码正文；非法字节返回 `None`，空正文是 `Some("")`。
    pub fn text(): String? { body.toString() }
}

/// 只在 `withHttpResponse` 消费回调内有效的响应流，按需读取正文。
pub class ClientStream {
    val closeStream: () -> Task<Unit>
    val reader: BodyReader
    val closed: AtomicInt = AtomicInt()
    val completed: Locked<FrozenList<Header>?> = Locked<FrozenList<Header>?>(None)
    /// 在打开流时已收到的最终 HTTP 状态码。
    pub val status: Int
    /// 最终响应的只读首部快照，保留出现顺序和重复字段。
    pub val headers: FrozenList<Header>

    /// Construct a response for a custom transport from its read and close operations.
    pub init(status: Int, headers: FrozenList<Header>, read: () -> Task<Result<Bytes?, HttpClientError>>, close: () -> Task<Unit>,
        readTrailers: () -> FrozenList<Header> = () => { FrozenList<Header>([]) }) {
        this.status = status
        this.headers = headers
        this.closeStream = close
        val snapshot = completed
        this.reader = BodyReader(async (): Result<Bytes?, Error> => {
            val bytes = (await read())?
            if bytes == None {
                val fields = readTrailers()
                snapshot.update { _ => Some(fields) }
            }
            Ok(bytes)
        })
    }

    /// 按 ASCII 大小写无关匹配返回首个同名首部值。
    pub fn header(name: String): Bytes? { firstHeader(headers, name) }
    /// 按出现顺序返回所有同名值，不消费正文。
    pub fn headerValues(name: String): List<Bytes> { matchingHeaders(headers, name) }
    /// Read the single Content-Type field as a structured media type.
    pub fn mediaType(): Result<MediaType?, HttpError> { readMediaType(headerValues("Content-Type")) }
    /// Trailing fields become available once consumption reaches a successful EOF.
    pub fn trailers(): FrozenList<Header>? { completed.snapshot() }
    /// 等待下一字节块；正常结束为 `Ok(None)`。同时只允许一个挂起读取，取消会关闭传输。
    pub async fn read(): Result<Bytes?, HttpClientError> {
        if closed.load() != 0 { return Err(HttpClientError(HttpClientErrorKind.Closed, 0)) }
        match await reader.readChunk() {
            Ok(value) => Ok(value),
            Err(error) => Err((error.original as? HttpClientError) ?? HttpClientError(HttpClientErrorKind.Busy, 0)),
        }
    }
    /// Access the same response cursor through the shared HTTP body type.
    pub fn payload(): Body { Body.Stream(this as dyn AsyncReader) }
    /// Read the next available response bytes into caller memory.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        if closed.load() != 0 { return ReadResult.Failed(0, Error(HttpClientError(HttpClientErrorKind.Closed, 0))) }
        await reader.readInto(destination)
    }
    /// Close the response and await transport cleanup.
    pub async fn close(): Unit { markClosed(); await closeStream() }

    fn markClosed(): Unit { closed.store(1) }
}

async fn closeClientStream(handle: ManagedHandle): Unit { val _ = await lyraHttpClientCloseAsync(handle) }

fn responseHeaders(response: ManagedHandle): FrozenList<Header> {
    val headers: List<Header> = []
    for index in 0..<lyraHttpClientHeaderCount(response) {
        headers.add(Header(lyraHttpClientHeaderName(response, index), lyraHttpClientHeaderValue(response, index)))
    }
    FrozenList(headers)
}

fn responseError(response: ManagedHandle): HttpClientError {
    val status = lyraHttpClientErrorKind(response)
    val kind = match status {
        1 => HttpClientErrorKind.InvalidRequest,
        2 => HttpClientErrorKind.TimedOut,
        3 => HttpClientErrorKind.TooLarge,
        4 => HttpClientErrorKind.TooManyRedirects,
        5 => HttpClientErrorKind.RedirectRejected,
        6 => HttpClientErrorKind.Tls,
        7 => HttpClientErrorKind.Network,
        8 => HttpClientErrorKind.Cancelled,
        9 => HttpClientErrorKind.Busy,
        10 => HttpClientErrorKind.Closed,
        11 => HttpClientErrorKind.Unsupported,
        _ => throw Exception("unexpected native HTTP client status"),
    }
    HttpClientError(kind, lyraHttpClientErrorCode(response))
}

fn streamsRequest(request: ClientRequest): Bool {
    if let Some(_) = request.upload { return true }
    match request.body { Some(Stream(_)) => true, _ => false }
}

fn clientConfig(request: ClientRequest, options: HttpClientOptions): Result<ManagedHandle, HttpClientError> {
    if request.url.scheme() == None || request.url.host() == None || request.url.userInfo() != None || options.timeoutMs < 1 || options.timeoutMs > 2147483647 {
        return Err(HttpClientError(HttpClientErrorKind.InvalidRequest, 0))
    }
    val bytes = match request.body { Some(Buffered(value)) => value, _ => b"" }
    val streamed = streamsRequest(request)
    val count = request.headers.size
    val native = lyraHttpClientPrepare(request.method, request.url.toString(), request.url.requestTarget(), bytes, options.proxy ?? "", options.caPem ?? b"",
        request.upload.map { it.announcement } ?? "",
        options.connectTimeoutMs, options.timeoutMs, options.maxResponseBytes, options.maxRedirects,
        streamed || (match request.body { None => false, _ => true }), options.proxy != None, options.caPem != None, streamed, count)
    for index in 0..<count {
        val header = request.headers[index]
        lyraHttpClientSetHeader(native, index, header.name, header.value)
    }
    Ok(native)
}

fn prepareRequest(method: String, url: String, headers: List<Header>, body: Bytes?): Result<ClientRequest, HttpClientError> {
    val target = match Url.parse(url) {
        Ok(value) => value,
        Err(_) => { return Err(HttpClientError(HttpClientErrorKind.InvalidRequest, 0)) },
    }
    Ok(ClientRequest(method, target, FrozenList(headers), body.map { Body.Buffered(it) }))
}

/// 启动时向绝对 HTTP/HTTPS URL 发送请求并读完响应；`GET` 和 `HEAD` 不接受请求体。
/// HTTP 错误状态码仍返回响应，连接、校验或传输失败才返回 `HttpClientError`。
pub async fn httpRequest(method: String, url: String, headers: List<Header> = [], body: Bytes? = None,
    options: HttpClientOptions = HttpClientOptions(), transport: dyn ClientTransport = DefaultClientTransport() as dyn ClientTransport): Result<ClientResponse, HttpClientError> {
    await httpRequest(prepareRequest(method, url, headers, body)?, options, transport)
}

/// Send a buffered or streaming request and collect its response within the configured limit.
pub async fn httpRequest(request: ClientRequest, options: HttpClientOptions = HttpClientOptions(),
    transport: dyn ClientTransport = DefaultClientTransport() as dyn ClientTransport): Result<ClientResponse, HttpClientError> {
    if options.maxResponseBytes <= 0 { return Err(HttpClientError(HttpClientErrorKind.InvalidRequest, 0)) }
    await exchange<ClientResponse>(request, async (response: ClientStream): Result<ClientResponse, HttpClientError> => {
        match await readAllAsync(response, options.maxResponseBytes) {
            Ok(body) => Ok(ClientResponse(response.status, response.headers, body, response.trailers().unwrap())),
            Err(failure) => {
                if let Some(error) = failure.cause.original as? HttpClientError { return Err(error) }
                if let Some(error) = failure.cause.original as? IoError {
                    if error.kind == IoErrorKind.LimitExceeded { return Err(HttpClientError(HttpClientErrorKind.TooLarge, 0)) }
                }
                Err(HttpClientError(HttpClientErrorKind.InvalidResponse, 0, Some(failure.cause)))
            },
        }
    }, options, transport)
}

/// 收到最终响应头后调用 `consume`。回调退出时等待连接交接或关闭，未完成传输不会逃出作用域。
pub async fn withHttpResponse<T>(method: String, url: String, consume: (ClientStream) -> Task<Result<T, HttpClientError>>,
    headers: List<Header> = [], body: Bytes? = None, options: HttpClientOptions = HttpClientOptions(),
    transport: dyn ClientTransport = DefaultClientTransport() as dyn ClientTransport): Result<T, HttpClientError> {
    await exchange<T>(prepareRequest(method, url, headers, body)?, consume, options, transport)
}

/// 构造不带正文的冷 GET 请求，完成时返回已缓冲的完整响应。
pub fn httpGet(url: String, options: HttpClientOptions = HttpClientOptions(),
    transport: dyn ClientTransport = DefaultClientTransport() as dyn ClientTransport): Task<Result<ClientResponse, HttpClientError>> {
    httpRequest("GET", url, options: options, transport: transport)
}

fn nativeResponse(response: ManagedHandle): ClientStream {
    var trailerFields = FrozenList<Header>([])
    ClientStream(lyraHttpClientStatus(response), responseHeaders(response), async (): Result<Bytes?, HttpClientError> => {
        val result = await lyraHttpClientReadAsync(response)
        if lyraHttpClientErrorKind(result) != 0 { return Err(responseError(result)) }
        if lyraHttpClientHasBody(result) { return Ok(Some(lyraHttpClientBody(result))) }
        trailerFields = responseHeaders(result)
        Ok(None)
    }, () => { closeClientStream(response) }, () => { trailerFields })
}

struct ClientUpload(val names: FrozenList<String>, val announcement: String,
    val produce: (dyn AsyncWriter) -> Task<Result<FrozenList<Header>, TransferFailure>>)

/// Outbound request metadata and an optional buffered or streaming payload.
pub struct ClientRequest(
    /// HTTP method token.
    pub val method: String,
    /// Request URL. The default transport expects an absolute HTTP or HTTPS URL.
    pub val url: Url,
    /// Headers in send order, including repeated fields.
    pub val headers: FrozenList<Header> = FrozenList<Header>([]),
    /// Optional reader-backed or buffered payload. Writer-produced payloads are available through `writeBody`.
    pub val body: Body? = None,
    val upload: ClientUpload? = None,
) {
    /// Names the transport advertises in the request head before sending the body.
    pub val trailerNames: FrozenList<String> get() { upload.map { it.names } ?? FrozenList<String>([]) }

    /// Build a request whose producer writes the body and returns its trailers on success.
    /// The producer receives the transport's `AsyncWriter` for the duration of its scope.
    pub static fn streamWithTrailers(method: String, url: Url, names: FrozenList<String>,
        produce: (dyn AsyncWriter) -> Task<Result<FrozenList<Header>, TransferFailure>>,
        headers: FrozenList<Header> = FrozenList<Header>([])): Result<ClientRequest, HttpClientError> {
        val invalid = HttpClientError(HttpClientErrorKind.InvalidRequest, 0)
        if method == "GET" || method == "HEAD" || lyraHttpHeaderNameEqual(method, "CONNECT") || !httpToken(method.toBytes()) ||
            names.size == 0 || names.size > 100 { return Err(invalid) }
        for field in headers {
            if field.matches("Trailer") || field.matches("Transfer-Encoding") || field.matches("Content-Length") { return Err(invalid) }
        }
        val announcement = StringBuilder()
        var length = 0
        for index in 0..<names.size {
            val name = names[index]
            if !lyraHttpClientAllowedTrailerName(name) { return Err(invalid) }
            for earlier in 0..<index {
                if lyraHttpHeaderNameEqual(name, names[earlier]) { return Err(invalid) }
            }
            length += name.size + 2
            if length > 32768 { return Err(invalid) }
            if index != 0 { announcement.append(", ") }
            announcement.append(name)
        }
        Ok(ClientRequest(method, url, headers, upload: Some(ClientUpload(names, announcement.toString(), produce))))
    }

    /// Send this payload through a transport-supplied writer. A producer error retains its known I/O progress.
    /// The returned fields belong after the body, and the writer given to the producer closes when its scope ends.
    pub async fn writeBody(sink: dyn AsyncWriter): Result<FrozenList<Header>, HttpClientError> {
        if let Some(writer) = upload { return await produceClientBody(writer, sink) }
        if let Some(payload) = body {
            val result = match payload {
                Buffered(bytes) => await writeAllAsync(sink, ByteView.of(bytes)),
                Stream(source) => (await copyAsync(source, sink, ByteBuffer(16384))).map { {} },
            }
            if let Err(failure) = result { return Err(clientBodyFailure(failure)) }
        }
        Ok(FrozenList<Header>([]))
    }
}

/// The transport owns a response until `consume` and its structured children finish.
pub trait ClientTransport {
    /// Execute the request, call `consume` once with the final response and return its result after cleanup.
    /// Stream `writeBody` to the request body, advertise `trailerNames` in its head, and send the returned fields after the body.
    /// Return `Unsupported` before sending a request whose trailers cannot be carried by the transport.
    async fn exchange(request: ClientRequest, options: HttpClientOptions,
        consume: (ClientStream) -> Task<Result<Unit, HttpClientError>>): Result<Unit, HttpClientError>
}

fn clientBodyFailure(failure: TransferFailure): HttpClientError {
    HttpClientError(HttpClientErrorKind.Body, 0, Some(failure.cause), Some(failure))
}

class ScopedClientWriter(val sink: dyn AsyncWriter) {
    val state: AtomicInt = AtomicInt()
    val failure: Locked<TransferFailure?> = Locked<TransferFailure?>(None)

    fn close(): Unit { state.store(2) }

    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if !state.compareExchange(0, 1) {
            val kind = if state.load() == 2 { HttpClientErrorKind.Closed } else { HttpClientErrorKind.Busy }
            return Err(TransferFailure(0, Error(HttpClientError(kind, 0))))
        }
        defer { val _ = state.compareExchange(1, 0) }
        if source.size == 0 { return Ok(0) }
        val result = await sink.writeSome(source)
        if let Err(error) = result { failure.update { _ => Some(error) }; close() }
        result
    }
}

async fn produceClientBody(upload: ClientUpload, sink: dyn AsyncWriter): Result<FrozenList<Header>, HttpClientError> {
    val writer = ScopedClientWriter(sink)
    defer writer.close()
    val result = taskGroup { await upload.produce(writer as dyn AsyncWriter) }
    val fields = match result { Ok(value) => value, Err(error) => { return Err(clientBodyFailure(error)) } }
    if let Some(error) = writer.failure.snapshot() { return Err(clientBodyFailure(error)) }
    val invalid = HttpClientError(HttpClientErrorKind.InvalidRequest, 0)
    if fields.size > 100 { return Err(invalid) }
    var length = 0
    for field in fields {
        var declared = false
        for name in upload.names { if field.matches(name) { declared = true; break } }
        if !declared { return Err(invalid) }
        length += field.name.size + 4 + field.value.size
        if length > 32768 { return Err(invalid) }
        for index in 0..<field.value.size {
            val byte = field.value[index]
            if (byte < 32 && byte != 9) || byte == 127 { return Err(invalid) }
        }
    }
    Ok(fields)
}

class NativeClientWriter(val request: ManagedHandle) {
    var stopped: Bool = false

    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if source.size == 0 { return Ok(0) }
        val prefix = if source.size > 16384 { source.slice(0, 16384) } else { source }
        val bytes = match prefix.snapshot() {
            Ok(value) => value,
            Err(error) => { return Err(TransferFailure(0, Error(error))) },
        }
        val progress = await lyraHttpClientUploadAsync(request, bytes, false)
        if progress >= 0 { return Ok(progress) }
        stopped = true
        Err(TransferFailure(-1 - progress, Error(HttpClientError(HttpClientErrorKind.Closed, 0))))
    }
}

fn wireClientTrailers(fields: FrozenList<Header>): Bytes {
    var output = b""
    for field in fields { output += field.name.toBytes() + b": " + field.value + b"\r\n" }
    output
}

async fn consumeClient(request: ManagedHandle, consume: (ClientStream) -> Task<Result<Unit, HttpClientError>>): Result<Unit, HttpClientError> {
    await withResources<Result<Unit, HttpClientError>>(async (scope: ResourceScope): Result<Unit, HttpClientError> => {
        val response = await lyraHttpClientOpenAsync(request)
        if lyraHttpClientErrorKind(response) != 0 { return Err(responseError(response)) }
        val stream = scope.adopt(nativeResponse(response), async (value: ClientStream): Unit => { value.markClosed() })
        await consume(stream)
    })
}

async fn uploadAndAbortOnFailure(native: ManagedHandle, request: ClientRequest,
    exchanging: Task<Result<Unit, HttpClientError>>): Result<Unit, HttpClientError> {
    if await lyraHttpClientUploadAsync(native, b"", false) < 0 { return Ok({}) }
    val writer = NativeClientWriter(native)
    val result = await request.writeBody(writer as dyn AsyncWriter)
    if writer.stopped { return Ok({}) }
    match result {
        Ok(fields) => { val _ = await lyraHttpClientUploadAsync(native, wireClientTrailers(fields), true); Ok({}) },
        Err(error) => { exchanging.cancel(); Err(error) },
    }
}

/// The default HTTP/HTTPS transport, with streamed uploads and responses.
pub class DefaultClientTransport {
    /// Construct a transport using the SDK's shared libcurl connection pool.
    pub init() {}

    /// Execute the request, applying time, size and TLS limits. Requests with trailers use HTTP/1.1.
    pub async fn exchange(request: ClientRequest, options: HttpClientOptions,
        consume: (ClientStream) -> Task<Result<Unit, HttpClientError>>): Result<Unit, HttpClientError> {
        val native = clientConfig(request, options)?
        if streamsRequest(request) {
            return taskGroup {
                val exchanging = spawn consumeClient(native, consume)
                val uploading = spawn uploadAndAbortOnFailure(native, request, exchanging)
                val result = awaitOutcome(exchanging)
                uploading.cancel()
                match awaitOutcome(uploading) {
                    Completed(Err(error)) => { return Err(error) },
                    Failed(error) => throw error,
                    _ => {},
                }
                match result {
                    Completed(value) => value,
                    Failed(error) => throw error,
                    Cancelled(_) => Err(HttpClientError(HttpClientErrorKind.Cancelled, 0)),
                }
            }
        }
        await consumeClient(native, consume)
    }
}

/// Send a request through a replaceable HTTP transport and return the consumer's result.
pub async fn exchange<T>(request: ClientRequest, consume: (ClientStream) -> Task<Result<T, HttpClientError>>,
    options: HttpClientOptions = HttpClientOptions(), transport: dyn ClientTransport = DefaultClientTransport() as dyn ClientTransport): Result<T, HttpClientError> {
    val consumed = AtomicInt()
    var output: T? = None
    (await transport.exchange(request, options, async (stream: ClientStream): Result<Unit, HttpClientError> => {
        if !consumed.compareExchange(0, 1) { return Err(HttpClientError(HttpClientErrorKind.InvalidResponse, 0)) }
        output = Some((await consume(stream))?)
        Ok({})
    }))?
    match output { Some(value) => Ok(value), None => Err(HttpClientError(HttpClientErrorKind.InvalidResponse, 0)) }
}
