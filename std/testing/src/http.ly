import std.http.{HttpError, HttpServerOptions, Listener, Request, Response, Shutdown, listen, serve}
import std.task.{ResourceScope, withResources}

/// The loopback address of a server during its fixture scope.
pub struct HttpTestServer(
    /// The TCP port assigned by the host while the fixture is active.
    pub val port: Int,
) {
    /// Origin of the test server without a trailing slash.
    pub val baseUrl: String get() { "http://127.0.0.1:${port}" }
}

async fn closeListener(listener: Listener): Unit { await listener.closeAndWait() }

/// Serve a handler on an ephemeral loopback port for the duration of `body`.
/// A normal return drains the server. Failure and cancellation also wait for closure.
pub async fn withHttpServer<T>(handler: (Request) -> Task<Response>, body: (HttpTestServer) -> Task<T>,
    options: HttpServerOptions = HttpServerOptions()): Result<T, HttpError> {
    await withResources<Result<T, HttpError>>(async (scope: ResourceScope): Result<T, HttpError> => {
        val listener = scope.adopt(listen(0, options: options)?, closeListener)
        val shutdown = Shutdown()
        val server = spawn serve(listener, handler, shutdown)
        val result = await body(HttpTestServer(listener.port()))
        shutdown.request()
        await server
        Ok(result)
    })
}
