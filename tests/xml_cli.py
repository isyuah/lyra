import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

from platform_cli import assert_linkage, executable, isolated_environment


COMPILER = Path(sys.argv.pop(1)).resolve()

SOURCE = r'''
import std.io.{BlockingReader, BlockingWriter, ByteBuffer, GrowingBuffer, MemoryReader, readBytes, writeBytes}
import std.text.{StringBuilder}
import std.xml.{AsyncXmlReader, AsyncXmlWriter, XmlAttribute, XmlErrorKind, XmlLimits, XmlName, XmlNamespace, XmlNode, XmlWriter, parseXml}

async fn main(): Result<Unit, Error> {
    val source = BlockingReader(MemoryReader(readBytes("input.xml")?))
    val reader = AsyncXmlReader<BlockingReader<MemoryReader>>.open(source, buffer: ByteBuffer(3))?
    defer { val _ = reader.close() }
    val expanded = GrowingBuffer(4096)
    val writer = AsyncXmlWriter(BlockingWriter(expanded))
    val text = StringBuilder()
    var opened = 0
    while let Some(event) = (await reader.next())? {
        #assert(event.position.line >= 1 && event.position.column >= 1 && event.position.byteOffset >= 0)
        if let Start(name, attributes, declarations) = event.node {
            if name.local == "甲" {
                #assert(name.namespace == Some("urn:default") && name.prefix == None)
                #assert(attributes.size == 1 && declarations.size == 2)
                #assert(attributes[0].name == XmlName("atr", Some("urn:p"), Some("p")))
                #assert(attributes[0].value == "\r\t\n\"&")
            }
            opened += 1
        }
        if let Text(fragment) = event.node { text.append(fragment) }
        (await writer.write(event.node))?
    }
    writer.finish()?
    #assert(opened == 2 && text.toString() == "a<&b")
    writeBytes("output.xml", expanded.snapshot())?
    #assert(parseXml(readBytes("utf16.xml")?).isOk())
    #assert(match parseXml(b"<root>\n<child></root>") {
        Err(problem) => problem.kind == XmlErrorKind.Malformed && problem.position.unwrap().line == 2,
        Ok(_) => false,
    })
    #assert(match parseXml(b"<!DOCTYPE x SYSTEM 'file:///tmp/absent'><x/>") {
        Err(problem) => problem.kind == XmlErrorKind.Doctype,
        Ok(_) => false,
    })
    #assert(match parseXml(b"<a><b/></a>", XmlLimits(maxDepth: 1)) {
        Err(problem) => problem.kind == XmlErrorKind.Limit,
        Ok(_) => false,
    })
    #assert(match parseXml(b"<a/>", XmlLimits(maxBytes: 3)) {
        Err(problem) => problem.kind == XmlErrorKind.Limit,
        Ok(_) => false,
    })
    val local = XmlWriter(GrowingBuffer(1000))
    val emptyAttrs = FrozenList<XmlAttribute>([])
    val emptyNs = FrozenList<XmlNamespace>([])
    #assert(local.write(XmlNode.Start(XmlName("bad name"), emptyAttrs, emptyNs)).isErr())
    local.write(XmlNode.Start(XmlName("good"), emptyAttrs, emptyNs))?
    #assert(local.write(XmlNode.Text("bad\0text")).isErr())
    #assert(local.write(XmlNode.End(XmlName("wrong"))).isErr())
    local.write(XmlNode.End(XmlName("good")))?
    local.finish()?
    Ok({})
}
'''


class Xml(unittest.TestCase):
    def test_namespaces_streaming_codecs_and_limits(self):
        document = '<?xml version="1.0"?><甲 xmlns="urn:default" xmlns:p="urn:p" p:atr="&#13;&#9;&#10;&quot;&amp;">a<![CDATA[<]]>&amp;<p:字/>b<!--ok--><?go yes?></甲>'
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'src/main.ly').write_text(SOURCE, encoding='utf-8')
            (root / 'lyra.json').write_text('{"name":"test/xml","version":"0.1.0"}', encoding='utf-8')
            (root / 'input.xml').write_bytes(document.encode('utf-8'))
            (root / 'utf16.xml').write_bytes(document.encode('utf-16'))
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    app = executable(root / ('release' if flags else 'debug'))
                    built = subprocess.run([COMPILER, 'build', root, '-o', app, *flags], capture_output=True, timeout=60)
                    self.assertEqual(built.returncode, 0, built.stderr.decode())
                    assert_linkage(self, app)
                    run = subprocess.run([app], cwd=root, capture_output=True, env=isolated_environment(os.environ), timeout=20)
                    self.assertEqual(run.returncode, 0, run.stderr.decode())
                    result = ET.fromstring((root / 'output.xml').read_bytes())
                    self.assertEqual(result.tag, '{urn:default}甲')
                    self.assertEqual(result.attrib, {'{urn:p}atr': '\r\t\n"&'})
                    self.assertEqual(result[0].tag, '{urn:p}字')
                    self.assertEqual(''.join(result.itertext()), 'a<&b')


if __name__ == '__main__':
    unittest.main()
