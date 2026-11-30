import std.io.{ByteBuffer, ByteView, writeAllAsync}
import std.net.{Listener as NetListener, Transport, NetErrorKind}
import std.task.{ResourceScope, withResources}
import std.text.{StringOps}

extern fn lyraHttpExternalListener(options: ManagedHandle): ManagedHandle;
extern fn lyraHttpWireAttach(endpoint: ManagedHandle, http2: Bool): Task<ManagedHandle>;
extern fn lyraHttpWireStatus(wire: ManagedHandle): Int;
extern fn lyraHttpWireRead(wire: ManagedHandle): Task<Int>;
extern fn lyraHttpWireInput(wire: ManagedHandle, bytes: Bytes, status: Int): Task<Int>;
extern fn lyraHttpWireOutput(wire: ManagedHandle): Task<ManagedHandle>;
extern fn lyraHttpWireSent(wire: ManagedHandle, succeeded: Bool): Task<Int>;

async fn readWire(wire: ManagedHandle, transport: dyn Transport): Unit {
    val buffer = ByteBuffer(8192)
    while (await lyraHttpWireRead(wire)) == 0 {
        val result = await transport.readInto(buffer.writable())
        val count = match result { Data(size) => size, End(size) => size, Failed(size, _) => size }
        val status = match result { Data(_) => 0, End(_) => 1, Failed(_, _) => 2 }
        val bytes = buffer.view(0, count).snapshot().unwrap()
        if (await lyraHttpWireInput(wire, bytes, status)) != 0 || status != 0 { return }
    }
}

async fn writeWire(wire: ManagedHandle, transport: dyn Transport): Unit {
    while true {
        val result = await lyraHttpWireOutput(wire)
        val status = lyraHttpBodyReadStatus(result)
        val succeeded = match status {
            0 => match await writeAllAsync(transport, ByteView.of(lyraHttpBodyReadBytes(result))) { Ok(_) => true, _ => false },
            1 => match await transport.shutdownWrite() { Ok(_) => true, _ => false },
            _ => { return },
        }
        if (await lyraHttpWireSent(wire, succeeded)) != 0 || !succeeded { return }
    }
}

async fn wireSlot(listener: Listener, incoming: dyn NetListener, stop: Shutdown): Unit {
    while true {
        val more = await withResources<Bool>(async (scope: ResourceScope): Bool => {
            val transport = match await incoming.acceptTransport(scope) {
                Ok(value) => value,
                Err(error) => {
                    if error.kind == NetErrorKind.Handshake { return true }
                    if error.kind != NetErrorKind.Closed { throw Exception(error.message()) }
                    stop.request()
                    return false
                },
            }
            val wire = await lyraHttpWireAttach(listener.handle, transport.negotiatedProtocol() == Some(b"h2"))
            if lyraHttpWireStatus(wire) != 0 { return false }
            taskGroup {
                val input = spawn readWire(wire, transport)
                await writeWire(wire, transport)
                // Closing the transport wakes a pending read without cancelling its owner.
                await transport.close()
                await input
            };
            true
        })
        if !more { return }
    }
}

async fn closeIncoming(stop: Shutdown, incoming: dyn NetListener): Unit { await stop.wait(); await incoming.close() }

/// Use the HTTP server reactor with TCP, TLS or a caller-provided listener.
pub async fn serveTransport(incoming: dyn NetListener, handler: (Request) -> Task<Response>,
    options: HttpServerOptions = HttpServerOptions(), shutdown: Shutdown = Shutdown()): Result<Unit, HttpError> {
    await withResources<Result<Unit, HttpError>>(async (scope: ResourceScope): Result<Unit, HttpError> => {
        val _ = scope.adopt(incoming, (listener: dyn NetListener) => { listener.close() })
        val listener = listenerResult(lyraHttpExternalListener(serverOptions(options)), "serve")?
        val _ = scope.adopt(listener, (value: Listener) => { value.closeAndWait() })
        taskGroup {
            val closing = spawn closeIncoming(shutdown, incoming)
            val slots: List<Task<Unit>> = []
            for index in 0..<options.capacity * 2 { slots.add(spawn wireSlot(listener, incoming, shutdown)) }
            await serve(listener, handler, Some(shutdown))
            for slot in slots { slot.cancel() }
            closing.cancel()
        };
        Ok({})
    })
}
