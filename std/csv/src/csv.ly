import std.io.{AsyncReader, AsyncWriter, ByteBuffer, ByteView, ReadResult, Reader, TransferFailure, Writer, writeAll, writeAllAsync}
import std.sync.{AtomicInt, Mutex, withLock}
import std.text.{StringBuilder, StringOps}

extern fn lyraCsvCreate(separator: UInt8, field: Int, record: Int, columns: Int, expected: Int): ManagedHandle;
extern fn lyraCsvRead(decoder: ManagedHandle, source: ManagedHandle, finish: Bool): ManagedHandle;
extern fn lyraCsvStatus(result: ManagedHandle): Int;
extern fn lyraCsvConsumed(result: ManagedHandle): Int;
extern fn lyraCsvOffset(result: ManagedHandle): Int;
extern fn lyraCsvNumber(result: ManagedHandle): Int;
extern fn lyraCsvColumns(result: ManagedHandle): Int;
extern fn lyraCsvColumn(result: ManagedHandle, index: Int): String;

/// UTF-8 CSV dialect and per-record resource limits.
pub struct CsvOptions(
    /// The ASCII field separator, commonly comma or tab.
    pub val separator: UInt8 = 44,
    /// Maximum decoded UTF-8 bytes per field.
    pub val maxFieldBytes: Int = 1048576,
    /// Maximum encoded bytes per record including line delimiters.
    pub val maxRecordBytes: Int = 8388608,
    /// Maximum field count in one record.
    pub val maxColumns: Int = 1024,
    /// Exact column count required by the caller, if provided.
    pub val expectedColumns: Int? = None,
) {}

fn checkCsvOptions(options: CsvOptions): Unit {
    val separator = options.separator
    if separator == 0 || separator == 10 || separator == 13 || separator == 34 || separator >= 128 {
        throw BoundsError("CSV separator must be ASCII and distinct from quotes and line delimiters")
    }
    if options.maxFieldBytes < 0 || options.maxRecordBytes < 1 || options.maxColumns < 1 {
        throw BoundsError("invalid CSV size limit")
    }
    if let Some(expected) = options.expectedColumns {
        if expected < 1 || expected > options.maxColumns { throw BoundsError("invalid expected CSV column count") }
    }
}

/// A CSV syntax, resource limit or concurrency error.
pub enum CsvErrorKind {
    /// Malformed field quoting or record delimiter.
    Invalid,
    /// A decoded field contains invalid UTF-8.
    InvalidUtf8,
    /// A field exceeds the maximum decoded UTF-8 byte count.
    FieldLimit,
    /// A record exceeds the maximum encoded byte count, including delimiters.
    RecordLimit,
    /// A record contains more than the configured maximum number of fields.
    ColumnLimit,
    /// The record width differs from the configured exact count, or encoding received no fields.
    ColumnCount,
    /// An asynchronous read is already in progress or another operation holds the input range.
    Busy,
}

/// CSV failure with the record number and zero-based input byte offset when reading.
pub struct CsvError(
    /// The category for programmatic error handling.
    pub val kind: CsvErrorKind,
    /// One-based logical record number, when available. Quoted line breaks do not start a new record.
    pub val record: Int? = None,
    /// Zero-based offset from the start of the stream where the error was detected, when available.
    pub val byteOffset: Int? = None,
) {
    /// Describe the failure, appending the input byte offset when available.
    pub fn message(): String {
        val detail = match kind {
            Invalid => "invalid CSV quoting or record delimiter", InvalidUtf8 => "CSV field is not UTF-8",
            FieldLimit => "CSV field exceeds its byte limit", RecordLimit => "CSV record exceeds its byte limit",
            ColumnLimit => "CSV record has too many columns", ColumnCount => "unexpected CSV column count",
            Busy => "CSV read already in progress or input range is busy",
        }
        if let Some(offset) = byteOffset { detail + " at byte ${offset}" } else { detail }
    }
}

fn csvErrorKind(status: Int): CsvErrorKind {
    match status { 3 => CsvErrorKind.Invalid, 4 => CsvErrorKind.InvalidUtf8, 5 => CsvErrorKind.FieldLimit,
        6 => CsvErrorKind.RecordLimit, 7 => CsvErrorKind.ColumnLimit, 8 => CsvErrorKind.ColumnCount, _ => CsvErrorKind.Busy }
}

/// An independently retained record. Its number counts logical records, starting at 1.
pub struct CsvRecord(
    /// The logical record number, starting at 1.
    pub val number: Int,
    /// Decoded field values in their original order, including empty fields.
    pub val fields: FrozenList<String>,
) {}

class CsvWindow {
    val decoder: ManagedHandle
    val buffer: ByteBuffer
    var terminal: ReadResult = ReadResult.Data(0)
    var first: Int = 0
    var last: Int = 0
    var stopped: Bool = false

    init(options: CsvOptions, buffer: ByteBuffer) {
        checkCsvOptions(options)
        if buffer.capacity == 0 { throw BoundsError("CSV input buffer cannot be empty") }
        this.buffer = buffer
        decoder = lyraCsvCreate(options.separator, options.maxFieldBytes, options.maxRecordBytes, options.maxColumns, options.expectedColumns ?? 0)
    }

    fn received(result: ReadResult): Unit {
        val count = match result { Data(n) => n, End(n) => n, Failed(n, _) => n }
        if count < 0 || count > buffer.capacity { throw Exception("Reader reported an invalid byte count") }
        if let Data(0) = result { throw Exception("Reader made no progress") }
        terminal = result
        first = 0
        last = count
    }

    fn parse(finish: Bool): Result<CsvRecord?, Error>? {
        val step = lyraCsvRead(decoder, buffer.view(first, last).nativeHandle(), finish)
        first += lyraCsvConsumed(step)
        val status = lyraCsvStatus(step)
        match status {
            0 => None,
            1 => {
                val fields: List<String> = []
                for index in 0..<lyraCsvColumns(step) { fields.add(lyraCsvColumn(step, index)) }
                Some(Ok(Some(CsvRecord(lyraCsvNumber(step), FrozenList<String>(fields)))))
            },
            2 => { stopped = true; Some(Ok(None)) },
            _ => {
                if status != 9 { stopped = true }
                Some(Err(Error(CsvError(csvErrorKind(status), Some(lyraCsvNumber(step)), Some(lyraCsvOffset(step))))))
            },
        }
    }

    fn poll(): Result<CsvRecord?, Error>? {
        if stopped { return Some(Ok(None)) }
        if first < last {
            val ready = parse(false)
            if ready != None { return ready }
        }
        match terminal {
            End(_) => parse(true),
            Failed(_, error) => { stopped = true; Some(Err(error)) },
            Data(_) => None,
        }
    }
}

/// Stream UTF-8 CSV records with bounded buffering over any synchronous reader.
pub class CsvReader<R: Reader> {
    val source: R
    val window: CsvWindow
    val mutex: Mutex = Mutex()

    /// Borrow a synchronous reader and a nonempty scratch buffer. Invalid options or an empty buffer raise `BoundsError`.
    pub init(source: R, options: CsvOptions = CsvOptions(), buffer: ByteBuffer = ByteBuffer(8192)) {
        this.source = source
        window = CsvWindow(options, buffer)
    }

    /// Yield the next complete record, `None` at end of input, or the terminal failure.
    pub fn next(): Result<CsvRecord?, Error> {
        withLock(mutex) {
            var ready = window.poll()
            while ready == None {
                window.received(source.readInto(window.buffer.writable()))
                ready = window.poll()
            }
            ready.unwrap()
        }
    }
}

/// Stream UTF-8 CSV records over any asynchronous reader.
pub class AsyncCsvReader<R: AsyncReader> {
    val source: R
    val window: CsvWindow
    val busy: AtomicInt = AtomicInt()

    /// Borrow an asynchronous reader and a nonempty scratch buffer. Invalid options or an empty buffer raise `BoundsError`.
    pub init(source: R, options: CsvOptions = CsvOptions(), buffer: ByteBuffer = ByteBuffer(8192)) {
        this.source = source
        window = CsvWindow(options, buffer)
    }

    /// Await the next complete record. A competing read returns `Busy`.
    pub async fn next(): Result<CsvRecord?, Error> {
        if !busy.compareExchange(0, 1) { return Err(Error(CsvError(CsvErrorKind.Busy))) }
        defer busy.store(0)
        var ready = window.poll()
        while ready == None {
            window.received(await source.readInto(window.buffer.writable()))
            ready = window.poll()
        }
        ready.unwrap()
    }
}

extern fn lyraCharText(scalar: UInt32): String;

/// Encode a complete UTF-8 record, with RFC 4180 quoting and CRLF termination.
pub fn encodeRecord(fields: FrozenList<String>, options: CsvOptions = CsvOptions()): Result<Bytes, CsvError> {
    checkCsvOptions(options)
    if fields.size == 0 { return Err(CsvError(CsvErrorKind.ColumnCount)) }
    if fields.size > options.maxColumns { return Err(CsvError(CsvErrorKind.ColumnLimit)) }
    if let Some(expected) = options.expectedColumns {
        if fields.size != expected { return Err(CsvError(CsvErrorKind.ColumnCount)) }
    }
    val separator = lyraCharText(options.separator)
    val output = StringBuilder()
    for index in 0..<fields.size {
        val field = fields[index]
        if field.byteSize > options.maxFieldBytes { return Err(CsvError(CsvErrorKind.FieldLimit)) }
        val quoted = field.contains(separator) || field.contains("\r") || field.contains("\n") || field.contains("\"")
        val piece = if quoted { "\"" + field.replace("\"", "\"\"") + "\"" } else { field }
        val delimiter = if index > 0 { 1 } else { 0 }
        if piece.byteSize > options.maxRecordBytes - output.byteSize() - delimiter - 2 { return Err(CsvError(CsvErrorKind.RecordLimit)) }
        if index > 0 { output.append(separator) }
        output.append(piece)
    }
    output.append("\r\n")
    Ok(output.toString().toBytes())
}

/// Write one whole record, reporting the accepted byte prefix if the sink fails.
pub fn writeRecord<W: Writer>(sink: W, fields: FrozenList<String>, options: CsvOptions = CsvOptions()): Result<Unit, TransferFailure> {
    match encodeRecord(fields, options) {
        Ok(bytes) => writeAll(sink, ByteView.of(bytes)),
        Err(error) => Err(TransferFailure(0, Error(error))),
    }
}

/// Write one whole record to an asynchronous sink with downstream backpressure.
pub async fn writeRecordAsync<W: AsyncWriter>(sink: W, fields: FrozenList<String>, options: CsvOptions = CsvOptions()): Result<Unit, TransferFailure> {
    match encodeRecord(fields, options) {
        Ok(bytes) => await writeAllAsync(sink, ByteView.of(bytes)),
        Err(error) => Err(TransferFailure(0, Error(error))),
    }
}
