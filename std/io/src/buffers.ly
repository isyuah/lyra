extern fn lyraByteBufferCreate(capacity: Int): ManagedHandle;
extern fn lyraByteBufferView(buffer: ManagedHandle, start: Int, size: Int): ManagedHandle;
extern fn lyraBytesReadView(bytes: Bytes): ManagedHandle;
extern fn lyraByteSlicePart(view: ManagedHandle, start: Int, size: Int): ManagedHandle;
extern fn lyraByteBorrowStart(view: ManagedHandle, writing: Bool): ManagedHandle;
extern fn lyraByteBorrowEnd(lease: ManagedHandle): Unit;
extern fn lyraByteNativeRange(view: ManagedHandle): CPtr;
extern fn lyraIoViewSnapshot(view: ManagedHandle): ManagedHandle;
extern fn lyraIoViewGet(view: ManagedHandle, index: Int): Int;
extern fn lyraIoViewFind(view: ManagedHandle, value: UInt8): Int;
extern fn lyraIoViewSet(view: ManagedHandle, index: Int, value: UInt8): Int;
extern fn lyraIoViewFill(view: ManagedHandle, value: UInt8): Int;
extern fn lyraIoViewCopy(destination: ManagedHandle, source: ManagedHandle): Int;

fn checkRange(start: Int, end: Int, size: Int): Unit {
    if start < 0 || start > end || end > size { throw BoundsError("invalid byte range ${start}..<${end} for size ${size}") }
}

/// Fixed-capacity, zero-initialized byte storage with shared range views.
pub class ByteBuffer {
    val handle: ManagedHandle
    /// Total byte length, fixed for the lifetime of the buffer.
    pub val capacity: Int

    /// Allocate `capacity` zero bytes. Negative capacity raises `BoundsError`.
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
pub struct ByteView(
    val handle: ManagedHandle,
    /// Length of this range in bytes.
    pub val size: Int,
) {
    /// Opaque range handle for SDK bindings that acquire native byte leases.
    pub fn nativeHandle(): ManagedHandle { handle }
    /// Borrow all of `bytes` without copying it.
    pub static fn of(bytes: Bytes): ByteView { ByteView(lyraBytesReadView(bytes), bytes.size) }

    /// Restrict the view to a half-open range without copying.
    pub fn slice(start: Int, end: Int): ByteView {
        checkRange(start, end, size)
        if start == 0 && end == size { this }
        else { ByteView(lyraByteSlicePart(handle, start, end - start), end - start) }
    }

    /// Read one byte directly. A conflicting writable lease reports `Busy`.
    pub fn get(index: Int): Result<UInt8, IoError> {
        if index < 0 || index >= size { throw BoundsError("byte index ${index} out of bounds for size ${size}") }
        val value = lyraIoViewGet(handle, index)
        if value < 0 { Err(ioError("ByteView.get", value)) } else { Ok(value.toUInt8Checked().unwrap()) }
    }

    /// Find a single byte without copying the range.
    pub fn indexOf(value: UInt8): Result<Int?, IoError> {
        val offset = lyraIoViewFind(handle, value)
        if offset == -1 { Ok(None) }
        else if offset < 0 { Err(ioError("ByteView.indexOf", offset)) }
        else { Ok(Some(offset)) }
    }

    /// Borrow an opaque native range for a synchronous C adapter. The pointer is valid only in `use`.
    pub fn withNativeRange<T>(use: (CPtr) -> T): Result<T, IoError> {
        val lease = lyraByteBorrowStart(handle, false)
        if lease.isNull() { return Err(IoError(IoErrorKind.Busy, "ByteView.withNativeRange")) }
        defer lyraByteBorrowEnd(lease)
        Ok(use(lyraByteNativeRange(lease)))
    }

    /// Retain an independent immutable copy of the contents.
    pub fn snapshot(): Result<Bytes, IoError> {
        val result = lyraIoViewSnapshot(handle)
        val status = lyraIoBytesStatus(result)
        if status == 0 { Ok(lyraIoBytesValue(result)) } else { Err(ioError("ByteView.snapshot", status)) }
    }

    /// Reserve this range for reading until the callback and its child tasks finish.
    /// Use the callback's view for access. A conflicting borrow returns `Busy`.
    pub async fn withReadLease<T>(use: (ByteView) -> Task<T>): Result<T, IoError> {
        val lease = lyraByteBorrowStart(handle, false)
        if lease.isNull() { return Err(IoError(IoErrorKind.Busy, "ByteView.withReadLease")) }
        defer lyraByteBorrowEnd(lease)
        Ok(await use(ByteView(lease, size)))
    }
}

/// A writable range over a `ByteBuffer`. Views retain their storage.
pub struct MutableByteView(
    val handle: ManagedHandle,
    /// Length of this range in bytes.
    pub val size: Int,
) {
    /// Opaque writable range handle for SDK bindings that acquire native byte leases.
    pub fn nativeHandle(): ManagedHandle { handle }
    /// Share this range through a read-only view.
    pub fn view(): ByteView { ByteView(handle, size) }

    /// Restrict the writable view to a half-open range without copying.
    pub fn slice(start: Int, end: Int): MutableByteView {
        checkRange(start, end, size)
        if start == 0 && end == size { this }
        else { MutableByteView(lyraByteSlicePart(handle, start, end - start), end - start) }
    }

    /// Store one byte, returning `Busy` if the index is in a conflicting range.
    pub fn set(index: Int, value: UInt8): Result<Unit, IoError> {
        if index < 0 || index >= size { throw BoundsError("byte index ${index} out of bounds for size ${size}") }
        written("MutableByteView.set", lyraIoViewSet(handle, index, value))
    }

    /// Fill the entire range under one writable lease.
    pub fn fill(value: UInt8): Result<Unit, IoError> {
        written("MutableByteView.fill", lyraIoViewFill(handle, value))
    }

    /// Borrow a writable opaque native range for a synchronous C adapter. The pointer must stay inside `use`.
    pub fn withNativeRange<T>(use: (CPtr) -> T): Result<T, IoError> {
        val lease = lyraByteBorrowStart(handle, true)
        if lease.isNull() { return Err(IoError(IoErrorKind.Busy, "MutableByteView.withNativeRange")) }
        defer lyraByteBorrowEnd(lease)
        Ok(use(lyraByteNativeRange(lease)))
    }

    /// Copy into the prefix of this view. Overlapping read/write ranges report `Busy`.
    pub fn copyFrom(source: ByteView): Result<Unit, IoError> {
        if source.size > size { return Err(IoError(IoErrorKind.Invalid, "MutableByteView.copyFrom")) }
        written("MutableByteView.copyFrom", lyraIoViewCopy(slice(0, source.size).handle, source.handle))
    }

    /// Reserve this range for writing until the callback and its child tasks finish.
    /// Use the callback's view for access. A conflicting borrow returns `Busy`.
    pub async fn withWriteLease<T>(use: (MutableByteView) -> Task<T>): Result<T, IoError> {
        val lease = lyraByteBorrowStart(handle, true)
        if lease.isNull() { return Err(IoError(IoErrorKind.Busy, "MutableByteView.withWriteLease")) }
        defer lyraByteBorrowEnd(lease)
        Ok(await use(MutableByteView(lease, size)))
    }
}
