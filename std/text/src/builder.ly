extern fn lyraTextBuilderCreate(capacity: Int): ManagedHandle;
extern fn lyraTextBuilderAppend(builder: ManagedHandle, text: String): Unit;
extern fn lyraTextBuilderChar(builder: ManagedHandle, scalar: UInt32): Unit;
extern fn lyraTextBuilderSize(builder: ManagedHandle): Int;
extern fn lyraTextBuilderClear(builder: ManagedHandle): Unit;
extern fn lyraTextBuilderSnapshot(builder: ManagedHandle): String;

/// A reusable builder for UTF-8 strings. Each append copies only the new text.
pub class StringBuilder {
    val handle: ManagedHandle

    /// Start empty with an optional capacity hint in bytes.
    pub init(capacity: Int = 0) {
        if capacity < 0 { throw BoundsError("negative StringBuilder capacity") }
        handle = lyraTextBuilderCreate(capacity)
    }

    /// Append a complete piece of text, retaining embedded NULs.
    pub fn append(text: String): Unit { lyraTextBuilderAppend(handle, text) }
    /// Append one Unicode scalar.
    pub fn append(scalar: Char): Unit { lyraTextBuilderChar(handle, scalar.codePoint) }
    /// Current UTF-8 byte length.
    pub fn byteSize(): Int { lyraTextBuilderSize(handle) }
    /// Empty the builder while reusing its capacity.
    pub fn clear(): Unit { lyraTextBuilderClear(handle) }
    /// Return an independent immutable snapshot of the accumulated text.
    pub fn toString(): String { lyraTextBuilderSnapshot(handle) }
}
