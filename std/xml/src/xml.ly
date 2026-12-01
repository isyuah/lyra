import std.io.{AsyncReader, ByteBuffer, MemoryReader, ReadResult, Reader}
import std.sync.{AtomicInt, Mutex, withLock}
import std.text.{StringOps}

extern fn lyraXmlOpen(depth: Int, attributes: Int, events: Int): ManagedHandle;
extern fn lyraXmlFeed(parser: ManagedHandle, source: ManagedHandle, final: Bool): Int;
extern fn lyraXmlPeek(parser: ManagedHandle): Int;
extern fn lyraXmlPop(parser: ManagedHandle): Unit;
extern fn lyraXmlPosition(parser: ManagedHandle, field: Int): Int;
extern fn lyraXmlDetail(parser: ManagedHandle): String;
extern fn lyraXmlCount(parser: ManagedHandle, section: Int): Int;
extern fn lyraXmlField(parser: ManagedHandle, section: Int, index: Int, name: Bool): String;
extern fn lyraXmlClose(parser: ManagedHandle): Unit;

/// Byte offset from the start of input, and one-based line and column.
pub struct XmlPosition(
    /// Zero-based byte offset in the original input encoding.
    pub val byteOffset: Int,
    /// One-based source line.
    pub val line: Int,
    /// One-based character column within the source line.
    pub val column: Int,
) {}

/// Expanded name and the prefix used in the document, when present.
pub struct XmlName(
    /// The local name without a namespace prefix.
    pub val local: String,
    /// The resolved namespace URI, or `None` for a name without a namespace.
    pub val namespace: String? = None,
    /// The prefix as written, or `None` for an unprefixed name.
    pub val prefix: String? = None,
) {}

/// One attribute on an opening element. Namespace declarations use `XmlNamespace`.
pub struct XmlAttribute(
    /// The expanded attribute name. Unprefixed attributes have no namespace.
    pub val name: XmlName,
    /// The attribute text after XML reference expansion and whitespace normalization when parsed.
    pub val value: String,
) {}

/// A declaration on one element. A missing prefix is the default namespace.
pub struct XmlNamespace(
    /// The declared prefix, or `None` for the default namespace.
    pub val prefix: String?,
    /// The namespace URI. An empty URI clears the default namespace.
    pub val uri: String,
) {}

/// The XML 1.0 events consumed by writers and produced by readers.
pub enum XmlNode {
    /// An opening element with its attributes and namespace declarations introduced on that element.
    Start(XmlName, FrozenList<XmlAttribute>, FrozenList<XmlNamespace>),
    /// The closing event for an element, including after a self-closing tag.
    End(XmlName),
    /// Decoded character data, which may span several consecutive events.
    Text(String),
    /// Comment content without the surrounding delimiters.
    Comment(String),
    /// A processing instruction's target and data, in that order.
    Instruction(String, String),
}

/// Character data may span consecutive `Text` events. Attributes and declarations belong to their opening element.
pub struct XmlEvent(
    /// The event and its decoded content.
    pub val node: XmlNode,
    /// The source position reported for the event.
    pub val position: XmlPosition,
) {}

/// Categories of XML validation, parsing and stream errors.
pub enum XmlErrorKind {
    /// Invalid arguments, XML output content or document structure.
    Invalid,
    /// The input fails XML syntax or well-formedness checks.
    Malformed,
    /// The input contains a prohibited DOCTYPE declaration.
    Doctype,
    /// An input byte, depth, attribute or event limit was exceeded.
    Limit,
    /// Another operation is in progress or the parser cannot claim its input range.
    Busy,
    /// The reader or writer has been closed.
    Closed,
    /// The underlying input stream reported a failure.
    Input,
    /// The underlying output stream reported a failure.
    Output,
    /// The native parser could not be created or accept input.
    Native,
}

/// A failed XML operation with its category, diagnostic and any known source position or underlying error.
pub struct XmlError(
    /// The category for programmatic error handling.
    pub val kind: XmlErrorKind,
    /// The parser or writer diagnostic.
    pub val detail: String,
    /// The position in the original input, when available.
    pub val position: XmlPosition? = None,
    /// The underlying failure, when available. Output I/O errors retain `TransferFailure` here.
    pub val cause: Error? = None,
) {
    /// Format the diagnostic with its source position and underlying error, when available.
    pub fn message(): String {
        val location = if let Some(at) = position { " at line ${at.line}, column ${at.column} (byte ${at.byteOffset})" } else { "" }
        val reason = if let Some(error) = cause { " (${error.message})" } else { "" }
        "XML" + location + ": " + detail + reason
    }
}

/// Resource limits for an entire XML document. Declarations count towards the per-element attribute limit.
pub struct XmlLimits(
    /// Maximum input bytes in the original encoding, including any byte-order mark.
    pub val maxBytes: Int = 67108864,
    /// Maximum number of simultaneously open elements, counting the root as one.
    pub val maxDepth: Int = 256,
    /// Maximum attributes and namespace declarations combined on one opening element.
    pub val maxAttributes: Int = 1024,
    /// Maximum events across the document, counting each emitted text segment.
    pub val maxEvents: Int = 1048576,
) {}

fn expandedName(text: String): XmlName {
    val parts = text.split("\u{1f}")
    if parts.size == 1 { return XmlName(parts[0]) }
    XmlName(parts[1], Some(parts[0]), if parts.size == 3 { Some(parts[2]) } else { None })
}

fn location(parser: ManagedHandle): XmlPosition {
    XmlPosition(lyraXmlPosition(parser, 0), lyraXmlPosition(parser, 1), lyraXmlPosition(parser, 2))
}

fn nextEvent(parser: ManagedHandle, kind: Int): XmlEvent {
    val position = location(parser)
    val node = match kind {
        1 => {
            val name = expandedName(lyraXmlField(parser, 0, 0, true))
            val attributes: List<XmlAttribute> = []
            for index in 0..<lyraXmlCount(parser, 1) {
                attributes.add(XmlAttribute(expandedName(lyraXmlField(parser, 1, index, true)), lyraXmlField(parser, 1, index, false)))
            }
            val namespaces: List<XmlNamespace> = []
            for index in 0..<lyraXmlCount(parser, 2) {
                val prefix = lyraXmlField(parser, 2, index, true)
                namespaces.add(XmlNamespace(if prefix == "" { None } else { Some(prefix) }, lyraXmlField(parser, 2, index, false)))
            }
            XmlNode.Start(name, FrozenList(attributes), FrozenList(namespaces))
        },
        2 => XmlNode.End(expandedName(lyraXmlField(parser, 0, 0, true))),
        3 => XmlNode.Text(lyraXmlField(parser, 0, 0, false)),
        4 => XmlNode.Comment(lyraXmlField(parser, 0, 0, false)),
        _ => XmlNode.Instruction(lyraXmlField(parser, 0, 0, true), lyraXmlField(parser, 0, 0, false)),
    }
    lyraXmlPop(parser)
    XmlEvent(node, position)
}

class XmlInput(val parser: ManagedHandle, val scratch: ByteBuffer, var remaining: Int) {
    var upstream: XmlError? = None
    var terminal: Result<XmlEvent?, XmlError>? = None

    fn capacity(): Int { if remaining < scratch.capacity { remaining + 1 } else { scratch.capacity } }

    fn receive(result: ReadResult, requested: Int): Unit {
        val count = match result { Data(n) => n, End(n) => n, Failed(n, _) => n }
        if count < 0 || count > requested { throw Exception("Reader reported an invalid byte count") }
        if count == 0 { if let Data(_) = result { throw Exception("Reader made no progress") } }
        val available = if count > remaining { remaining } else { count }
        remaining -= available
        if let Failed(_, cause) = result { upstream = Some(XmlError(XmlErrorKind.Input, "input failed", cause: Some(cause))) }
        if available < count {
            val cause = upstream.map { Error(it) }
            upstream = Some(XmlError(XmlErrorKind.Limit, "XML byte limit exceeded", cause: cause))
        }
        val eof = match result { End(_) => available == count, _ => false }
        val status = lyraXmlFeed(parser, scratch.view(0, available).nativeHandle(), eof)
        if status != 0 {
            val kind = if status == 5 { XmlErrorKind.Busy } else { XmlErrorKind.Native }
            upstream = Some(XmlError(kind, "could not feed XML parser", cause: upstream.map { Error(it) }))
        }
    }

    fn complete(result: Result<XmlEvent?, XmlError>): Result<XmlEvent?, XmlError> {
        lyraXmlClose(parser)
        terminal = Some(result)
        result
    }

    fn poll(): Result<XmlEvent?, XmlError>? {
        if terminal != None { return terminal }
        val kind = lyraXmlPeek(parser)
        if kind > 0 { return Some(Ok(Some(nextEvent(parser, kind)))) }
        if kind == -1 { return Some(complete(Ok(None))) }
        if kind < 0 {
            val problem = match kind { -3 => XmlErrorKind.Doctype, -4 => XmlErrorKind.Limit, _ => XmlErrorKind.Malformed }
            val error = XmlError(problem, lyraXmlDetail(parser), Some(location(parser)), upstream.map { Error(it) })
            return Some(complete(Err(error)))
        }
        if let Some(error) = upstream {
            return Some(complete(Err(XmlError(error.kind, error.detail, Some(location(parser)), error.cause))))
        }
        None
    }

    fn close(): Unit {
        if terminal == None { val _ = complete(Err(XmlError(XmlErrorKind.Closed, "reader is closed"))) }
    }
}

fn openXmlInput(limits: XmlLimits, buffer: ByteBuffer): Result<XmlInput, XmlError> {
    if limits.maxBytes < 0 || limits.maxDepth < 0 || limits.maxAttributes < 0 || limits.maxEvents < 0 || buffer.capacity == 0 {
        return Err(XmlError(XmlErrorKind.Invalid, "invalid XML limits or buffer size"))
    }
    val parser = lyraXmlOpen(limits.maxDepth, limits.maxAttributes, limits.maxEvents)
    if parser.isNull() { Err(XmlError(XmlErrorKind.Native, "could not allocate XML parser")) }
    else { Ok(XmlInput(parser, buffer, limits.maxBytes)) }
}

/// A bounded namespace-aware XML 1.0 event reader. The reader borrows its source.
pub class XmlReader<R: Reader> {
    val source: R
    val input: XmlInput
    val mutex: Mutex = Mutex()
    init(source: R, input: XmlInput) { this.source = source; this.input = input }

    /// The parser recognizes XML byte-order marks. DOCTYPE and external entities are disabled.
    pub static fn open(source: R, limits: XmlLimits = XmlLimits(), buffer: ByteBuffer = ByteBuffer(16384)): Result<XmlReader<R>, XmlError> {
        Ok(XmlReader<R>(source, openXmlInput(limits, buffer)?))
    }

    /// Return the next event or verify end of document. A parse error contains the original source position.
    pub fn next(): Result<XmlEvent?, XmlError> {
        withLock(mutex) {
            var event = input.poll()
            while event == None {
                val size = input.capacity()
                input.receive(source.readInto(input.scratch.writable(0, size)), size)
                event = input.poll()
            }
            event.unwrap()
        }
    }

    /// Release the parser and leave the borrowed source open. Repeated calls are safe.
    pub fn close(): Unit { withLock(mutex) { input.close() } }
}

/// The same XML event reader over an asynchronous byte stream.
pub class AsyncXmlReader<R: AsyncReader> {
    val source: R
    val input: XmlInput
    val busy: AtomicInt = AtomicInt()
    init(source: R, input: XmlInput) { this.source = source; this.input = input }

    /// Borrow an asynchronous source and a nonempty scratch buffer. The parser detects byte-order marks and rejects DOCTYPE.
    pub static fn open(source: R, limits: XmlLimits = XmlLimits(), buffer: ByteBuffer = ByteBuffer(16384)): Result<AsyncXmlReader<R>, XmlError> {
        Ok(AsyncXmlReader<R>(source, openXmlInput(limits, buffer)?))
    }

    /// Read an event. Canceling an in-flight operation closes this parser.
    pub async fn next(): Result<XmlEvent?, XmlError> {
        if !busy.compareExchange(0, 1) { return Err(XmlError(XmlErrorKind.Busy, "reader is in use")) }
        var delivered = false
        defer {
            if !delivered { input.close() }
            busy.store(0)
        }
        var event = input.poll()
        while event == None {
            val size = input.capacity()
            input.receive(await source.readInto(input.scratch.writable(0, size)), size)
            event = input.poll()
        }
        delivered = true
        event.unwrap()
    }

    /// Release the parser and leave the source open. Returns `Busy` while a read is in progress.
    pub fn close(): Result<Unit, XmlError> {
        if !busy.compareExchange(0, 1) { return Err(XmlError(XmlErrorKind.Busy, "reader is in use")) }
        defer busy.store(0)
        input.close()
        Ok({})
    }
}

/// Decode a complete XML document into independent events, with the same limits as streaming input.
pub fn parseXml(content: Bytes, limits: XmlLimits = XmlLimits()): Result<FrozenList<XmlEvent>, XmlError> {
    val reader = XmlReader<MemoryReader>.open(MemoryReader(content), limits)?
    defer reader.close()
    val events: List<XmlEvent> = []
    while let Some(event) = reader.next()? { events.add(event) }
    Ok(FrozenList(events))
}
