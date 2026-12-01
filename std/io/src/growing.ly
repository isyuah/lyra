import std.sync.{Mutex, withLock}

extern fn lyraIoGrowingCreate(capacity: Int): ManagedHandle;
extern fn lyraIoGrowingWrite(buffer: ManagedHandle, source: ManagedHandle, limit: Int): Int;
extern fn lyraIoGrowingSize(buffer: ManagedHandle): Int;
extern fn lyraIoGrowingClear(buffer: ManagedHandle): Unit;
extern fn lyraIoGrowingSnapshot(buffer: ManagedHandle): Bytes;

/// A reusable, growing byte sink with an explicit upper bound on storage.
pub class GrowingBuffer {
    val handle: ManagedHandle
    val mutex: Mutex = Mutex()
    /// Maximum number of bytes accepted between calls to `clear`.
    pub val maxBytes: Int

    /// Start empty with an optional allocation hint. Invalid sizes raise `BoundsError`.
    pub init(maxBytes: Int, initialCapacity: Int = 0) {
        if initialCapacity < 0 || initialCapacity > maxBytes { throw BoundsError("invalid growing buffer capacity or limit") }
        this.maxBytes = maxBytes
        this.handle = lyraIoGrowingCreate(initialCapacity)
    }

    /// Append the largest prefix that fits. A full buffer reports `LimitExceeded`.
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        if source.size == 0 { return Ok(0) }
        withLock(mutex) {
            val count = lyraIoGrowingWrite(handle, source.handle, maxBytes)
            if count < 0 { Err(TransferFailure(0, Error(ioError("GrowingBuffer.writeSome", count)))) } else { Ok(count) }
        }
    }

    /// Current number of bytes in the buffer.
    pub fn size(): Int { withLock(mutex) { lyraIoGrowingSize(handle) } }

    /// Return an independent immutable copy of the current contents.
    pub fn snapshot(): Bytes { withLock(mutex) { lyraIoGrowingSnapshot(handle) } }

    /// Discard the current contents and retain the allocated capacity for reuse.
    pub fn clear(): Unit { withLock(mutex) { lyraIoGrowingClear(handle) } }
}

/// Collect a borrowed stream up to `maxBytes`, reporting progress and failure beyond the limit.
pub fn readAll<R: Reader>(source: R, maxBytes: Int, buffer: ByteBuffer = ByteBuffer(65536)): Result<Bytes, TransferFailure> {
    val collected = GrowingBuffer(maxBytes)
    val _ = copy(source, collected, buffer)?
    Ok(collected.snapshot())
}

class GrowingAsyncWriter(val sink: GrowingBuffer) {
    async fn writeSome(source: ByteView): Result<Int, TransferFailure> { sink.writeSome(source) }
}

/// Collect a borrowed asynchronous stream up to `maxBytes`, reusing the supplied scratch buffer.
pub async fn readAllAsync<R: AsyncReader>(source: R, maxBytes: Int, buffer: ByteBuffer = ByteBuffer(65536)): Result<Bytes, TransferFailure> {
    val collected = GrowingBuffer(maxBytes)
    val _ = await copyAsync(source, GrowingAsyncWriter(collected), buffer)?
    Ok(collected.snapshot())
}
