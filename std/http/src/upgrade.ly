import std.io.{ByteView, MutableByteView, ReadResult, TransferFailure}
import std.net.{NetError, NetErrorKind, SocketAddress, Transport}
import std.task.{ResourceScope, withResources}

extern fn lyraHttpUpgradeRequested(request: ManagedHandle, protocol: String): Bool;
extern fn lyraHttpUpgradeStartAsync(request: ManagedHandle, protocol: String, headers: ManagedHandle, scope: ManagedHandle): Task<Int>;
extern fn lyraHttpUpgradeReadAsync(request: ManagedHandle, destination: ManagedHandle): Task<ManagedHandle>;
extern fn lyraHttpUpgradeWriteAsync(request: ManagedHandle, source: ManagedHandle): Task<ManagedHandle>;
extern fn lyraHttpUpgradeShutdownAsync(request: ManagedHandle): Task<Int>;
extern fn lyraHttpUpgradeTransferStatus(result: ManagedHandle): Int;
extern fn lyraHttpUpgradeTransferCount(result: ManagedHandle): Int;
extern fn lyraHttpUpgradeTransferUncertain(result: ManagedHandle): Bool;

fn upgradeError(operation: String, status: Int): NetError {
    val kind = match lyraHttpErrorKind(status) {
        1 => NetErrorKind.Invalid,
        2 => NetErrorKind.Closed,
        10 => NetErrorKind.Busy,
        12 => NetErrorKind.Unsupported,
        _ => NetErrorKind.Transport,
    }
    NetError(operation, "upgraded transport error (code ${status})", Some(status), kind)
}

class UpgradeTransport(val handle: ManagedHandle) {
    async fn readInto(destination: MutableByteView): ReadResult {
        if destination.size == 0 { return ReadResult.Data(0) }
        val result = await lyraHttpUpgradeReadAsync(handle, destination.nativeHandle())
        val count = lyraHttpUpgradeTransferCount(result)
        match lyraHttpUpgradeTransferStatus(result) {
            0 => ReadResult.Data(count),
            -1 => ReadResult.End(count),
            status => ReadResult.Failed(count, Error(upgradeError("upgrade.read", status))),
        }
    }

    async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if source.size == 0 { return Ok(0) }
        val result = await lyraHttpUpgradeWriteAsync(handle, source.nativeHandle())
        val status = lyraHttpUpgradeTransferStatus(result)
        val count = lyraHttpUpgradeTransferCount(result)
        if status == 0 { Ok(count) }
        else { Err(TransferFailure(count, Error(upgradeError("upgrade.write", status)), lyraHttpUpgradeTransferUncertain(result))) }
    }

    async fn shutdownWrite(): Result<Unit, NetError> {
        val status = await lyraHttpUpgradeShutdownAsync(handle)
        if status == 0 { Ok({}) } else { Err(upgradeError("upgrade.shutdownWrite", status)) }
    }

    async fn close(): Unit { await lyraHttpRequestCloseAsync(handle) }
    fn negotiatedProtocol(): Bytes? { None }
    fn remoteAddress(): SocketAddress? { requestPeer(handle) }
}

async fn runUpgrade(handle: ManagedHandle, protocol: String, headers: ManagedHandle,
    use: (dyn Transport) -> Task<Unit>): Result<Unit, HttpError> {
    await withResources<Result<Unit, HttpError>>(async (scope: ResourceScope): Result<Unit, HttpError> => {
        val status = await lyraHttpUpgradeStartAsync(handle, protocol, headers, scope.nativeHandle())
        if status != 0 { return Err(httpError("respond", status)) }
        await use(UpgradeTransport(handle) as dyn Transport)
        Ok({})
    })
}
