extern fn lyraByteBufferCreate(capacity: Int): ManagedHandle;
extern fn lyraByteBufferView(buffer: ManagedHandle, start: Int, size: Int): ManagedHandle;
extern fn lyraBytesReadView(bytes: Bytes): ManagedHandle;
extern fn lyraByteSlicePart(view: ManagedHandle, start: Int, size: Int): ManagedHandle;
extern fn lyraIoViewSnapshot(view: ManagedHandle): ManagedHandle;
extern fn lyraIoViewSet(view: ManagedHandle, index: Int, value: UInt8): Int;
extern fn lyraIoViewCopy(destination: ManagedHandle, source: ManagedHandle): Int;

fn checkRange(start: Int, end: Int, size: Int): Unit {
    if start < 0 || start > end || end > size { throw BoundsError("invalid byte range ${start}..<${end} for size ${size}") }
}

/// Fixed-capacity, zero-initialized byte storage with shared range views.
pub class ByteBuffer {
    val handle: ManagedHandle
    pub val capacity: Int

    pub init(capacity: Int) {
        if capacity < 0 { throw BoundsError("negative byte buffer capacity") }
        this.handle = lyraByteBufferCreate(capacity)
        this.capacity = capacity
    }

    /// Shared writable view over the entire buffer.
    pub fn writable(): MutableByteView { writable(0, capacity) }
    /// Shared writable view of the half-open byte range.
    pub fn writable(start: Int, end: Int): MutableByteView {
        checkRange(start, end, capacity)
        MutableByteView(lyraByteBufferView(handle, start, end - start), end - start)
    }

    /// Shared read-only view over the entire buffer.
    pub fn view(): ByteView { writable().view() }
    /// Shared read-only view of the half-open byte range.
    pub fn view(start: Int, end: Int): ByteView { writable(start, end).view() }
}

/// A read-only range over immutable bytes or a mutable buffer.
pub struct ByteView(val handle: ManagedHandle, pub val size: Int) {
    pub fn nativeHandle(): ManagedHandle { handle }
    /// Borrow all of `bytes` without copying it.
    pub static fn of(bytes: Bytes): ByteView { ByteView(lyraBytesReadView(bytes), bytes.size) }

    /// Restrict the view to a half-open range without copying.
    pub fn slice(start: Int, end: Int): ByteView {
        checkRange(start, end, size)
        if start == 0 && end == size { this }
        else { ByteView(lyraByteSlicePart(handle, start, end - start), end - start) }
    }

    /// Retain an independent immutable copy of the contents.
    pub fn snapshot(): Result<Bytes, IoError> {
        val result = lyraIoViewSnapshot(handle)
        val status = lyraIoBytesStatus(result)
        if status == 0 { Ok(lyraIoBytesValue(result)) } else { Err(ioError("ByteView.snapshot", status)) }
    }
}

/// A writable range over a `ByteBuffer`. Views retain their storage.
pub struct MutableByteView(val handle: ManagedHandle, pub val size: Int) {
    pub fn nativeHandle(): ManagedHandle { handle }
    pub fn view(): ByteView { ByteView(handle, size) }

    pub fn slice(start: Int, end: Int): MutableByteView {
        checkRange(start, end, size)
        if start == 0 && end == size { this }
        else { MutableByteView(lyraByteSlicePart(handle, start, end - start), end - start) }
    }

    pub fn set(index: Int, value: UInt8): Result<Unit, IoError> {
        if index < 0 || index >= size { throw BoundsError("byte index ${index} out of bounds for size ${size}") }
        written("MutableByteView.set", lyraIoViewSet(handle, index, value))
    }

    /// Copy into the prefix of this view. Overlapping read/write ranges report `Busy`.
    pub fn copyFrom(source: ByteView): Result<Unit, IoError> {
        if source.size > size { return Err(IoError(IoErrorKind.Invalid, "MutableByteView.copyFrom")) }
        written("MutableByteView.copyFrom", lyraIoViewCopy(slice(0, source.size).handle, source.handle))
    }
}
