extern fn lyraIoReadStdin(destination: ManagedHandle): ManagedHandle;
extern fn lyraIoWriteStandard(source: ManagedHandle, errorStream: Bool): ManagedHandle;
extern fn lyraIoFlushStandard(errorStream: Bool): Int;
extern fn lyraIoIsTerminal(stream: Int): Bool;

/// The process's shared standard input as a byte reader.
pub struct StandardInput() {
    /// Whether this stream is attached to a terminal.
    pub fn isTerminal(): Bool { lyraIoIsTerminal(0) }
    /// Read into caller storage from the same cursor used by `readLine`.
    pub fn readInto(destination: MutableByteView): ReadResult {
        readProgress(lyraIoReadStdin(destination.handle), "stdin.readInto")
    }
}

/// A process-owned standard output stream. Its lifetime is the process lifetime.
pub struct StandardOutput(val errorStream: Bool) {
    /// I/O error from flushing the selected process output stream.
    pub type FlushError = IoError
    /// Whether this stream is attached to a terminal.
    pub fn isTerminal(): Bool { lyraIoIsTerminal(if errorStream { 2 } else { 1 }) }
    /// Write a prefix without text or newline conversion.
    pub fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        writeProgress(lyraIoWriteStandard(source.handle, errorStream), if errorStream { "stderr.writeSome" } else { "stdout.writeSome" })
    }

    /// Flush this stream to the process's output destination.
    pub fn flush(): Result<Unit, IoError> {
        written(if errorStream { "stderr.flush" } else { "stdout.flush" }, lyraIoFlushStandard(errorStream))
    }
}

/// Borrow the standard input stream.
pub fn stdin(): StandardInput { StandardInput() }

/// Borrow the standard output stream.
pub fn stdout(): StandardOutput { StandardOutput(false) }

/// Borrow the standard error stream.
pub fn stderr(): StandardOutput { StandardOutput(true) }
