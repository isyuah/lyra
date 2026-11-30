import std.http.{listen, HttpError, Request, Response}
import std.io.{IoError, readLine}
import std.task.{ResourceScope, withResources}

fn requireHttp<T>(result: Result<T, HttpError>): T {
    match result { Ok(value) => value, Err(error) => throw Exception(error.message()) }
}

fn requireIo<T>(result: Result<T, IoError>): T {
    match result { Ok(value) => value, Err(error) => throw Exception(error.message()) }
}

async fn observe(target: Task<Unit>): Unit { await target }
async fn group(child: Task<Unit>): Unit { spawn child; }

async fn watchDisconnect(request: Request, handler: Task<Unit>): Unit {
    if await request.waitDisconnect() { handler.cancel() }
}

async fn handle(request: Request, work: Task<Unit>, probe: Task<Unit>): Unit {
    spawn work;
    spawn probe;
    await work
    print("handler resumed")
    requireHttp(await request.respond(Response.text(200, "done")))
}

async fn main(): Unit {
    val server = requireHttp(listen(0))
    print(server.port())
    val work = withResources<Unit>(async (scope: ResourceScope): Unit => {
        await blocking {
            val _ = scope.adopt({}, async (resource: Unit): Unit => { print("resource closed") })
            defer print("worker released")
            print("worker waiting")
            #assert(requireIo(readLine()) == Some("continue"))
        }
    })
    val probe = observe(work)
    requireHttp(await server.withAccepted<Unit>(5000, async (request: Request) => {
        taskGroup {
            val serving = spawn handle(request, work, probe)
            val watcher = spawn watchDisconnect(request, serving)
            await group(observe(probe))
            print("cancellation observed")
            val _ = awaitOutcome(serving)
            watcher.cancel()
        };
    }))
    print("request closed")
    print("request group closed")

    requireHttp(await server.withAccepted<Unit>(5000, async (request: Request) => {
        requireHttp(await request.respond(Response.text(200, "ready")))
    }))
    await server.closeAndWait()
}
