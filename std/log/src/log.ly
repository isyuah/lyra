import std.io.{ByteView, IoError, Writer, writeAll, writeError}
import std.json.{JsonValue, jsonObject, jsonString, quoteJson}
import std.sync.{Mutex, withLock}
import std.task.{trace}
import std.time.{ClockSource, Instant, SystemClock}

/// 日志严重程度，从 `Debug` 到 `Error` 逐级升高。
pub enum LogLevel {
    /// 用于调试细节的最低级别，默认不输出。
    Debug,
    /// 普通运行事件，也是默认输出阈值。
    Info,
    /// 需要关注、但应用仍可继续处理的情况。
    Warn,
    /// 用于报告失败的最高级别。
    Error,
}

/// 日志记录的单行文本格式。
pub enum LogFormat {
    /// 带引号转义的可读文本，适合直接查看。
    Text,
    /// 每条日志是一个 JSON 对象，便于机器解析。
    Json,
}

fn levelName(level: LogLevel): String {
    match level { Debug => "DEBUG", Info => "INFO", Warn => "WARN", Error => "ERROR" }
}

fn levelRank(level: LogLevel): Int {
    match level { Debug => 0, Info => 1, Warn => 2, Error => 3 }
}

/// A complete immutable event that sinks can serialize, store, or forward.
pub struct LogRecord(
    /// UTC timestamp when the record was created.
    pub val time: Instant,
    /// Severity of this event.
    pub val level: LogLevel,
    /// Name of the logger that emitted the event.
    pub val logger: String,
    /// Human-readable event message before formatting and escaping.
    pub val message: String,
    /// Trace identifier from the current task context, if set.
    pub val traceId: String?,
    /// Optional JSON object containing structured event fields.
    pub val fields: JsonValue?,
) {}

/// Receive one event synchronously. Implementations define their cross-domain synchronization.
pub trait LogSink {
    /// Accept one complete record and return any error encountered by the sink.
    fn emit(record: LogRecord): Result<Unit, Error>
}

/// Format one escaped record, without a trailing line separator.
pub fn formatRecord(record: LogRecord, format: LogFormat): String {
    val time = record.time.toString()
    val label = levelName(record.level)
    match format {
        Text => {
            var output = "${time} ${label} ${quoteJson(record.logger)} ${quoteJson(record.message)}"
            if let Some(traceId) = record.traceId { output += " trace=" + quoteJson(traceId) }
            if let Some(data) = record.fields { output += " fields=" + data.encode() }
            output
        },
        Json => {
            val object = jsonObject().put("time", jsonString(time)).put("level", jsonString(label))
                .put("logger", jsonString(record.logger)).put("message", jsonString(record.message))
            if let Some(traceId) = record.traceId { object.put("trace", jsonString(traceId)); }
            if let Some(data) = record.fields { object.put("fields", data); }
            object.build().encode()
        },
    }
}

/// Serialize each record atomically with respect to other calls to this sink.
/// The sink borrows its writer. The owner retains responsibility for flushing and closing it.
pub class WriterSink {
    val writer: dyn Writer
    val format: LogFormat
    val mutex: Mutex = Mutex()

    /// Borrow the writer and use the selected format for each line.
    pub init(writer: dyn Writer, format: LogFormat = LogFormat.Text) {
        this.writer = writer
        this.format = format
    }

    /// Emit one record and an LF using the writer's short-write contract.
    pub fn emit(record: LogRecord): Result<Unit, Error> {
        val text = (formatRecord(record, format) + "\n").toBytes()
        withLock(mutex) {
            match writeAll(writer, ByteView.of(text)) {
                Ok(_) => Ok({}),
                Err(failure) => Err(Error(failure, cause: failure.cause)),
            }
        }
    }
}

/// Write escaped records to the standard error stream.
pub class Logger(
    /// 标在每条日志里的来源名称。
    pub val name: String,
    /// 最低输出级别，低于阈值的记录被丢弃。
    pub val minimum: LogLevel = LogLevel.Info,
    /// Format used by the stderr sink.
    pub val format: LogFormat = LogFormat.Text,
) {
    /// Create a logger that delivers records to a custom sink.
    pub static fn toSink(name: String, sink: dyn LogSink, minimum: LogLevel = LogLevel.Info,
        clock: dyn ClockSource = SystemClock() as dyn ClockSource): EventLogger {
        EventLogger(name, sink, minimum, clock)
    }

    /// 写入一条指定级别的日志。`fields` 给出时须是 JSON 对象；写出失败返回 I/O 错误。
    pub fn log(level: LogLevel, message: String, fields: JsonValue? = None): Result<Unit, IoError> {
        if levelRank(level) < levelRank(minimum) { return Ok({}) }
        writeError(formatRecord(logRecord(SystemClock().now(), level, name, message, fields), format) + "\n")
    }

    /// 写入调试日志，默认级别阈值会过滤这条记录。
    pub fn debug(message: String, fields: JsonValue? = None): Result<Unit, IoError> { log(LogLevel.Debug, message, fields) }
    /// 按 `Info` 级别记录普通运行事件。
    pub fn info(message: String, fields: JsonValue? = None): Result<Unit, IoError> { log(LogLevel.Info, message, fields) }
    /// 按 `Warn` 级别记录警告。
    pub fn warn(message: String, fields: JsonValue? = None): Result<Unit, IoError> { log(LogLevel.Warn, message, fields) }
    /// 按 `Error` 级别记录失败。
    pub fn error(message: String, fields: JsonValue? = None): Result<Unit, IoError> { log(LogLevel.Error, message, fields) }
}

fn logRecord(time: Instant, level: LogLevel, name: String, message: String, fields: JsonValue?): LogRecord {
    if let Some(data) = fields {
        if !data.isObject() { throw Exception("log fields must be a JSON object") }
    }
    val currentTrace = trace()
    LogRecord(time, level, name, message, if currentTrace == "" { None } else { Some(currentTrace) }, fields)
}

/// A logger which dispatches complete events to an explicit sink and obtains time from an explicit clock.
pub class EventLogger(
    /// Source name included in each event.
    pub val name: String,
    /// Destination for records that pass the severity threshold.
    pub val sink: dyn LogSink,
    /// Lowest severity emitted to the sink.
    pub val minimum: LogLevel = LogLevel.Info,
    /// Clock used to timestamp emitted records.
    pub val clock: dyn ClockSource = SystemClock() as dyn ClockSource,
) {
    /// Emit a structured event, preserving the sink's original failure.
    pub fn log(level: LogLevel, message: String, fields: JsonValue? = None): Result<Unit, Error> {
        if levelRank(level) < levelRank(minimum) { return Ok({}) }
        sink.emit(logRecord(clock.now(), level, name, message, fields))
    }

    /// Emit a `Debug` event; the default threshold filters it out.
    pub fn debug(message: String, fields: JsonValue? = None): Result<Unit, Error> { log(LogLevel.Debug, message, fields) }
    /// Emit an `Info` event for ordinary application activity.
    pub fn info(message: String, fields: JsonValue? = None): Result<Unit, Error> { log(LogLevel.Info, message, fields) }
    /// Emit a `Warn` event for a condition that needs attention.
    pub fn warn(message: String, fields: JsonValue? = None): Result<Unit, Error> { log(LogLevel.Warn, message, fields) }
    /// Emit an `Error` event reporting a failure.
    pub fn error(message: String, fields: JsonValue? = None): Result<Unit, Error> { log(LogLevel.Error, message, fields) }
}
