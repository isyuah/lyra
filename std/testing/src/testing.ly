pub import std.fs.{MemoryFileSystem}
pub import std.time.{ManualClock}

import std.log.{LogRecord}
import std.sync.{Mutex, withLock}

/// Collect log events from any execution domain for assertions on structured data.
pub class RecordingLogSink {
    val entries: List<LogRecord> = []
    val mutex: Mutex = Mutex()

    /// Create an empty sink for recording log events.
    pub init() {}

    /// Append an event under the same lock used to take snapshots.
    pub fn emit(record: LogRecord): Result<Unit, Error> {
        withLock(mutex) { entries.add(record) }
        Ok({})
    }

    /// Return an independent read-only snapshot in delivery order.
    pub fn snapshot(): FrozenList<LogRecord> { withLock(mutex) { FrozenList(entries) } }
}
