import std.collections.{stringSet}
import std.io.{AsyncWriter, ByteView, GrowingBuffer, Writer, writeAll, writeAllAsync}
import std.sync.{AtomicInt, Mutex, withLock}
import std.text.{StringBuilder, StringOps, simpleLowercase}

const xmlNamespace: String = "http://www.w3.org/XML/1998/namespace"
const xmlnsNamespace: String = "http://www.w3.org/2000/xmlns/"

fn nameStart(c: UInt32): Bool {
    c == 95 || (c >= 65 && c <= 90) || (c >= 97 && c <= 122) ||
    (c >= 0xC0 && c <= 0xD6) || (c >= 0xD8 && c <= 0xF6) || (c >= 0xF8 && c <= 0x2FF) ||
    (c >= 0x370 && c <= 0x37D) || (c >= 0x37F && c <= 0x1FFF) || (c >= 0x200C && c <= 0x200D) ||
    (c >= 0x2070 && c <= 0x218F) || (c >= 0x2C00 && c <= 0x2FEF) || (c >= 0x3001 && c <= 0xD7FF) ||
    (c >= 0xF900 && c <= 0xFDCF) || (c >= 0xFDF0 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0xEFFFF)
}

fn namePart(c: UInt32): Bool {
    nameStart(c) || c == 45 || c == 46 || (c >= 48 && c <= 57) || c == 0xB7 ||
    (c >= 0x0300 && c <= 0x036F) || (c >= 0x203F && c <= 0x2040)
}

fn validName(value: String, colon: Bool = false): Bool {
    if value == "" { return false }
    var start = true
    for scalar in value {
        val c = scalar.codePoint
        if !(if colon && c == 58 { true } else if start { nameStart(c) } else { namePart(c) }) { return false }
        start = false
    }
    true
}

fn xmlCharacter(c: UInt32): Bool {
    c == 9 || c == 10 || c == 13 || (c >= 32 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD) || c >= 0x10000
}

fn validText(value: String): Bool {
    for scalar in value { if !xmlCharacter(scalar.codePoint) { return false } }
    true
}

fn xmlSpace(text: String): Bool {
    for scalar in text {
        match scalar.codePoint { 9 | 10 | 13 | 32 => {}, _ => { return false } }
    }
    true
}

fn appendEscaped(out: StringBuilder, text: String, attribute: Bool): Result<Unit, XmlError> {
    for scalar in text {
        match scalar.codePoint {
            38 => { out.append("&amp;") },
            60 => { out.append("&lt;") },
            62 => { out.append("&gt;") },
            13 => { out.append("&#13;") },
            34 => { if attribute { out.append("&quot;") } else { out.append(scalar) } },
            9 => { if attribute { out.append("&#9;") } else { out.append(scalar) } },
            10 => { if attribute { out.append("&#10;") } else { out.append(scalar) } },
            c => {
                if !xmlCharacter(c) { return Err(XmlError(XmlErrorKind.Invalid, "text contains a character forbidden in XML 1.0")) }
                out.append(scalar)
            },
        }
    }
    Ok({})
}

fn appendAttribute(out: StringBuilder, name: String, value: String): Result<Unit, XmlError> {
    out.append(" " + name + "=\"")
    appendEscaped(out, value, true)?
    out.append("\"")
    Ok({})
}

fn lookupNamespace(declarations: FrozenList<XmlNamespace>, prefix: String): String? {
    for declaration in declarations {
        if (declaration.prefix ?? "") == prefix { return Some(declaration.uri) }
    }
    None
}

struct XmlFrame(val name: XmlName, val declarations: FrozenList<XmlNamespace>)

class XmlMarkup {
    val frames: List<XmlFrame> = []
    var rootSeen: Bool = false

    fn namespaceUri(prefix: String, additions: FrozenList<XmlNamespace>): String {
        if prefix == "xml" { return xmlNamespace }
        if let Some(uri) = lookupNamespace(additions, prefix) { return uri }
        for index in 0..<frames.size {
            if let Some(uri) = lookupNamespace(frames[frames.size - 1 - index].declarations, prefix) { return uri }
        }
        ""
    }

    fn qualified(name: XmlName): String {
        if let Some(prefix) = name.prefix { prefix + ":" + name.local } else { name.local }
    }

    fn checkName(name: XmlName, attribute: Bool, additions: FrozenList<XmlNamespace>): Result<String, XmlError> {
        val prefix = name.prefix ?? ""
        if !validName(name.local) || (name.prefix != None && !validName(prefix)) || prefix == "xmlns" ||
            (attribute && prefix == "" && name.local == "xmlns") {
            return Err(XmlError(XmlErrorKind.Invalid, "invalid XML name " + qualified(name)))
        }
        val actual = if attribute && prefix == "" { "" } else { namespaceUri(prefix, additions) }
        if actual != (name.namespace ?? "") || (prefix != "" && actual == "") {
            return Err(XmlError(XmlErrorKind.Invalid, "namespace of " + qualified(name) + " does not match its declaration"))
        }
        Ok(qualified(name))
    }

    fn start(name: XmlName, attributes: FrozenList<XmlAttribute>, namespaces: FrozenList<XmlNamespace>): Result<String, XmlError> {
        if frames.size == 0 && rootSeen { return Err(XmlError(XmlErrorKind.Invalid, "document already has a root element")) }
        val declarations = stringSet()
        for decl in namespaces {
            val prefix = decl.prefix ?? ""
            if (decl.prefix != None && !validName(prefix)) || prefix == "xmlns" || decl.uri == xmlnsNamespace ||
                (prefix == "xml") != (decl.uri == xmlNamespace) || (prefix != "" && decl.uri == "") || !declarations.add(prefix) {
                return Err(XmlError(XmlErrorKind.Invalid, "invalid or duplicate XML namespace declaration"))
            }
        }
        val label = checkName(name, false, namespaces)?
        val output = StringBuilder()
        output.append("<" + label)
        for decl in namespaces {
            val reserved = if let Some(prefix) = decl.prefix { "xmlns:" + prefix } else { "xmlns" }
            appendAttribute(output, reserved, decl.uri)?
        }
        val keys = stringSet()
        for item in attributes {
            val key = (item.name.namespace ?? "") + "\u{1f}" + item.name.local
            if !keys.add(key) { return Err(XmlError(XmlErrorKind.Invalid, "duplicate expanded attribute name")) }
            appendAttribute(output, checkName(item.name, true, namespaces)?, item.value)?
        }
        output.append(">")
        frames.add(XmlFrame(name, namespaces))
        rootSeen = true
        Ok(output.toString())
    }

    fn end(name: XmlName): Result<String, XmlError> {
        if frames.size == 0 || frames[frames.size - 1].name != name {
            return Err(XmlError(XmlErrorKind.Invalid, "closing XML name does not match the open element"))
        }
        val _ = frames.removeAt(frames.size - 1)
        Ok("</" + qualified(name) + ">")
    }

    fn render(node: XmlNode): Result<String, XmlError> {
        match node {
            Start(name, attributes, namespaces) => start(name, attributes, namespaces),
            End(name) => end(name),
            Text(text) => {
                if frames.size == 0 && !xmlSpace(text) { return Err(XmlError(XmlErrorKind.Invalid, "character data is outside the root element")) }
                val output = StringBuilder()
                appendEscaped(output, text, false)?
                Ok(output.toString())
            },
            Comment(text) => {
                if !validText(text) || text.contains("--") || text.endsWith("-") {
                    return Err(XmlError(XmlErrorKind.Invalid, "invalid XML comment"))
                }
                Ok("<!--" + text + "-->")
            },
            Instruction(target, text) => {
                if !validName(target, colon: true) || simpleLowercase(target) == "xml" || !validText(text) || text.contains("?>") {
                    return Err(XmlError(XmlErrorKind.Invalid, "invalid XML processing instruction"))
                }
                Ok("<?" + target + (if text == "" { "" } else { " " + text }) + "?>")
            },
        }
    }

    fn finish(): Result<Unit, XmlError> {
        if !rootSeen || frames.size != 0 { Err(XmlError(XmlErrorKind.Invalid, "XML document is incomplete")) }
        else { Ok({}) }
    }
}

/// Incrementally write a UTF-8 XML document. Namespace declarations are scoped to their element.
pub class XmlWriter<W: Writer> {
    val sink: W
    val markup: XmlMarkup = XmlMarkup()
    val mutex: Mutex = Mutex()
    var closed: Bool = false

    /// Start a UTF-8 document on the borrowed synchronous sink.
    pub init(sink: W) { this.sink = sink }

    /// Validate and write one event. On a sink failure, the writer closes and the error retains transfer progress for the event.
    pub fn write(node: XmlNode): Result<Unit, XmlError> {
        withLock(mutex) {
            if closed { return Err(XmlError(XmlErrorKind.Closed, "writer is closed")) }
            val text = markup.render(node)?
            match writeAll(sink, ByteView.of(text.toBytes())) {
                Ok(_) => Ok({}),
                Err(error) => { closed = true; Err(XmlError(XmlErrorKind.Output, "output failed", cause: Some(Error(error)))) },
            }
        }
    }

    /// Verify a single complete root. Leaves the borrowed sink open.
    pub fn finish(): Result<Unit, XmlError> {
        withLock(mutex) {
            if closed { return Err(XmlError(XmlErrorKind.Closed, "writer is closed")) }
            markup.finish()?
            closed = true
            Ok({})
        }
    }
}

/// Incrementally write the same XML events to an asynchronous sink.
pub class AsyncXmlWriter<W: AsyncWriter> {
    val sink: W
    val markup: XmlMarkup = XmlMarkup()
    val busy: AtomicInt = AtomicInt()
    var closed: Bool = false

    /// Start a UTF-8 document on the borrowed asynchronous sink.
    pub init(sink: W) { this.sink = sink }

    /// Cancellation during a write closes the XML writer.
    pub async fn write(node: XmlNode): Result<Unit, XmlError> {
        if !busy.compareExchange(0, 1) { return Err(XmlError(XmlErrorKind.Busy, "writer is in use")) }
        defer busy.store(0)
        if closed { return Err(XmlError(XmlErrorKind.Closed, "writer is closed")) }
        val text = markup.render(node)?
        var delivered = false
        defer { if !delivered { closed = true } }
        match await writeAllAsync(sink, ByteView.of(text.toBytes())) {
            Ok(_) => { delivered = true; Ok({}) },
            Err(error) => Err(XmlError(XmlErrorKind.Output, "output failed", cause: Some(Error(error)))),
        }
    }

    /// Verify a single complete root and close the writer, leaving the sink open. Returns `Busy` during a write.
    pub fn finish(): Result<Unit, XmlError> {
        if !busy.compareExchange(0, 1) { return Err(XmlError(XmlErrorKind.Busy, "writer is in use")) }
        defer busy.store(0)
        if closed { return Err(XmlError(XmlErrorKind.Closed, "writer is closed")) }
        markup.finish()?
        closed = true
        Ok({})
    }
}

/// Explicit mapping between application values and XML event sequences.
pub struct XmlCodec<T>(val encodeNodes: (T) -> Result<FrozenList<XmlNode>, XmlError>, val decodeEvents: (FrozenList<XmlEvent>) -> Result<T, XmlError>) {
    /// Decode one complete document before passing its events to the mapping.
    pub fn decode(bytes: Bytes, limits: XmlLimits = XmlLimits()): Result<T, XmlError> { decodeEvents(parseXml(bytes, limits)?) }

    /// Serialize the mapped events into a bounded in-memory document.
    pub fn encode(value: T, maxBytes: Int = 67108864): Result<Bytes, XmlError> {
        if maxBytes < 0 { return Err(XmlError(XmlErrorKind.Invalid, "negative XML output limit")) }
        val nodes = encodeNodes(value)?
        val sink = GrowingBuffer(maxBytes)
        val writer = XmlWriter(sink)
        for node in nodes { writer.write(node)? }
        writer.finish()?
        Ok(sink.snapshot())
    }
}
