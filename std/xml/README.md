# `std.xml`

`XmlReader` and `AsyncXmlReader` emit XML 1.0 events from any `std.io` byte source. Events preserve expanded names, prefixes, namespace declarations, attributes, text, comments and processing instructions. A text node can span several events. Each event or parse error includes the original byte offset, line and column. `XmlLimits` bounds input bytes, nesting, attributes and events. The parser accepts UTF-8 and UTF-16 and rejects DOCTYPE declarations.

`XmlWriter` and `AsyncXmlWriter` serialize events as UTF-8. The writer validates XML characters, name matching, scoped namespace bindings and a single document root. `finish()` checks that the document is complete. The caller owns the underlying stream. `parseXml` collects a bounded document, and `XmlCodec<T>` provides explicit application-value mappings over events.
