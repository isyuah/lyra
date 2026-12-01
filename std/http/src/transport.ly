import std.io.{ByteBuffer, ByteView, writeAllAsync}
import std.net.{Listener as NetListener, Transport, NetErrorKind}
import std.task.{ResourceScope, withResources}
import std.text.{StringOps}

extern fn lyraHttpExternalListener(options: ManagedHandle): ManagedHandle;
extern fn lyraHttpWireAttach(endpoint: ManagedHandle, http2: Bool, host: String, port: Int, scope: Int): Task<ManagedHandle>;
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

async fn runWire(wire: ManagedHandle, transport: dyn Transport): Unit {
    taskGroup {
        val input = spawn readWire(wire, transport)
        await writeWire(wire, transport)
        // Closing the transport wakes a pending read without cancelling its owner.
        await transport.close()
        await input
    };
}

async fn serveWire(listener: Listener, incoming: dyn NetListener, stop: Shutdown, admitted: Channel<Bool>): Unit {
    val keepAccepting = await withResources<Bool>(async (scope: ResourceScope): Bool => {
        val transport = match await incoming.acceptTransport(scope) {
            Ok(value) => value,
            Err(error) => {
                if error.kind == NetErrorKind.Handshake { return true }
                if error.kind != NetErrorKind.Closed { throw Exception(error.message()) }
                stop.request()
                return false
            },
        }
        val peer = transport.remoteAddress()
        val host = if let Some(address) = peer { address.ip.toString() } else { "" }
        val port = if let Some(address) = peer { address.port } else { -1 }
        val id = if let Some(address) = peer { address.scopeId } else { 0 }
        val wire = await lyraHttpWireAttach(listener.handle, transport.negotiatedProtocol() == Some(b"h2"), host, port, id)
        if lyraHttpWireStatus(wire) != 0 { return false }
        val _ = admitted.trySend(true)
        await runWire(wire, transport)
        true
    })
    val _ = admitted.trySend(keepAccepting)
}

async fn acceptWires(listener: Listener, incoming: dyn NetListener, stop: Shutdown): Unit {
    while true {
        val admitted = Channel<Bool>(1)
        spawn serveWire(listener, incoming, stop, admitted);
        if (await admitted.receive()) != Some(true) { return }
    }
}

async fn closeIncoming(stop: Shutdown, incoming: dyn NetListener): Unit { await stop.wait(); await incoming.close() }

async fn serveWires(listener: Listener, incoming: dyn NetListener, stop: Shutdown): Unit {
    for index in 0..<lyraHttpIncomingLimit(listener.handle) { spawn acceptWires(listener, incoming, stop); }
}

/// Use the HTTP server reactor with TCP, TLS or a caller-provided listener.
pub async fn serveTransport(incoming: dyn NetListener, handler: (Request) -> Task<Response>,
    options: HttpServerOptions = HttpServerOptions(), shutdown: Shutdown = Shutdown()): Result<Unit, HttpError> {
    await withResources<Result<Unit, HttpError>>(async (scope: ResourceScope): Result<Unit, HttpError> => {
        val _ = scope.adopt(incoming, (listener: dyn NetListener) => { listener.close() })
        val listener = listenerResult(lyraHttpExternalListener(serverOptions(options)), "serve")?
        val _ = scope.adopt(listener, (value: Listener) => { value.closeAndWait() })
        taskGroup {
            val servingWires = spawn serveWires(listener, incoming, shutdown)
            val closing = spawn closeIncoming(shutdown, incoming)
            await serve(listener, handler, Some(shutdown))
            shutdown.request()
            await closing
            servingWires.cancel()
        };
        Ok({})
    })
}
