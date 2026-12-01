import std.io.{ByteView, MutableByteView, ReadResult, TransferFailure}
import std.task.{ResourceScope}

extern fn lyraNetOpenLocal(name: Bytes, namedPipe: Bool, listen: Bool, backlog: Int, scoped: Bool): Task<ManagedHandle>;

/// Name of a byte-stream endpoint on the same machine.
pub enum LocalAddress {
    /// Linux Unix-domain socket pathname. Use an absolute native path under a directory you control.
    Unix(Bytes),
    /// Windows local named pipe. Supply just the pipe's name, such as `"my-app"`.
    NamedPipe(String),
}

fn openLocal(address: LocalAddress, listen: Bool, backlog: Int, scoped: Bool): Task<ManagedHandle> {
    match address {
        Unix(path) => lyraNetOpenLocal(path, false, listen, backlog, scoped),
        NamedPipe(name) => lyraNetOpenLocal(name.toBytes(), true, listen, backlog, scoped),
    }
}

/// A connected Unix socket or Windows named pipe with one read and one write in flight allowed.
pub class LocalConnection {
    val socket: ManagedHandle
    init(socket: ManagedHandle) { this.socket = socket }

    /// Read into caller storage, retaining the byte count on EOF or failure.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        await readSocket(socket, "local read", destination)
    }

    /// Send a prefix of the source, holding its buffer until the host finishes the operation.
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        await writeSocket(socket, "local write", source)
    }

    /// Deliver write EOF while leaving the read side available. Windows named pipes return `Unsupported`.
    pub async fn shutdownWrite(): Result<Unit, NetError> { await shutdownSocket(socket, "local shutdown") }

    /// A local connection has no negotiated application protocol.
    pub fn negotiatedProtocol(): Bytes? { None }

    /// Close both sides and wait for native cleanup. Closing again is safe.
    pub async fn close(): Unit { await closeSocket(socket) }
}

/// A cancellable listener for local byte streams. Independent accepts may wait concurrently.
pub class LocalListener {
    val socket: ManagedHandle
    init(socket: ManagedHandle) { this.socket = socket }

    /// Accept the next connection and transfer ownership to the caller.
    pub async fn accept(): Result<LocalConnection, NetError> {
        val result = await lyraNetControlAsync(acceptOp, socket, false)
        Ok(LocalConnection(socketResult("local accept", result)?))
    }

    /// Accept through the shared listener interface and register cleanup with `scope`.
    pub async fn acceptTransport(scope: ResourceScope): Result<dyn Transport, NetError> {
        val result = await lyraNetAcceptScoped(socket, scope.nativeHandle())
        Ok(LocalConnection(socketResult("local accept", result)?) as dyn Transport)
    }

    /// Run a callback with the next connection, releasing it on return or cancellation.
    pub async fn withAccepted<T>(body: (LocalConnection) -> Task<T>): Result<T, NetError> {
        val result = await lyraNetControlAsync(acceptOp, socket, true)
        Ok(await body(LocalConnection(socketResult("local accept", result)?)))
    }

    /// Stop accepting. On Linux, remove the bound pathname if it still identifies the listener's socket entry.
    pub async fn close(): Unit { await closeSocket(socket) }
}

/// Connect to a local endpoint. A busy Windows pipe reports `Busy` so the caller controls retry and deadlines.
pub async fn dialLocal(address: LocalAddress): Result<LocalConnection, NetError> {
    val result = await openLocal(address, false, 0, false)
    Ok(LocalConnection(socketResult("local dial", result)?))
}

/// Run a callback with a local connection whose resources follow its structured task lifetime.
pub async fn withLocal<T>(address: LocalAddress, body: (LocalConnection) -> Task<T>): Result<T, NetError> {
    val result = await openLocal(address, false, 0, true)
    Ok(await body(LocalConnection(socketResult("local dial", result)?)))
}

/// Bind a local listener using host access rules. An existing endpoint is never replaced.
/// `backlog` is the Linux listen queue hint. Windows keeps one pipe instance ready for admission.
pub async fn listenLocal(address: LocalAddress, backlog: Int = 128): Result<LocalListener, NetError> {
    val result = await openLocal(address, true, backlog, false)
    Ok(LocalListener(socketResult("local listen", result)?))
}

/// Bind a local listener for the lifetime of a callback and its child tasks.
pub async fn withLocalListener<T>(address: LocalAddress, body: (LocalListener) -> Task<T>, backlog: Int = 128): Result<T, NetError> {
    val result = await openLocal(address, true, backlog, true)
    Ok(await body(LocalListener(socketResult("local listen", result)?)))
}
