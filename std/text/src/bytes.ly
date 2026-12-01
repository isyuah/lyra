/// Literal searching of raw bytes. Positions are byte offsets and input need not be UTF-8.
pub extension BytesOps for Bytes {
    /// Whether `prefix` occurs at byte zero.
    fn startsWith(prefix: Bytes): Bool { prefix.size <= this.size && byteMatch(this, prefix, 0) }

    /// Whether `suffix` ends at the input's last byte.
    fn endsWith(suffix: Bytes): Bool { suffix.size <= this.size && byteMatch(this, suffix, this.size - suffix.size) }

    /// Search from the supplied byte offset. An empty fragment matches at that offset.
    fn indexOf(fragment: Bytes, start: Int = 0): Int? {
        if start < 0 || start > this.size { throw BoundsError("byte search start is outside the input") }
        if fragment.size == 0 { return Some(start) }
        val found = nextMatch(this, fragment, prefixLengths(fragment), start)
        if found < 0 { None } else { Some(found - fragment.size) }
    }

    /// Search for the final occurrence, including overlapping occurrences.
    fn lastIndexOf(fragment: Bytes): Int? {
        if fragment.size == 0 { return Some(this.size) }
        val lengths = prefixLengths(fragment)
        var prefix = 0
        var last: Int? = None
        for index in 0..<this.size {
            val byte = this[index]
            while prefix > 0 && byte != fragment[prefix] { prefix = lengths[prefix - 1] }
            if byte == fragment[prefix] { prefix += 1 }
            if prefix == fragment.size {
                last = Some(index + 1 - prefix)
                prefix = lengths[prefix - 1]
            }
        }
        last
    }

    /// Whether the raw byte fragment occurs in the input.
    fn contains(fragment: Bytes): Bool { this.indexOf(fragment) != None }
}
