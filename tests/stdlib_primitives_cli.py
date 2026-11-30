from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()


class StandardLibraryPrimitives(unittest.TestCase):
    def test_primitives(self):
        source = r'''
import std.encoding.{Base64, Base64Alphabet, Encoding, Hex, encodeBase64, decodeBase64, encodeHex, decodeHex}
import std.hash.{Sha256, sha256}
import std.io.{copy, MemoryReader}
import std.rand.{Random, secureBytes}
import std.regex.{Regex}
import std.uuid.{Uuid}

async fn main(): Result<Unit, Error> {
    #assert(encodeHex(b"\0\xff") == "00ff")
    #assert(decodeHex("00fF")? == b"\0\xff")
    #assert(encodeBase64(b"f") == "Zg==")
    #assert(decodeBase64("Zm9vYmFy")? == b"foobar")
    #assert(encodeBase64(b"\xff\xee", alphabet: Base64Alphabet.UrlSafe, padded: false) == "_-4")
    #assert(decodeBase64("_-4", alphabet: Base64Alphabet.UrlSafe, padded: false)? == b"\xff\xee")
    #assert(match decodeBase64("Zh==") { Err(error) => error.byteOffset == Some(1), _ => false })
    #assert(match decodeBase64("Zg=+") { Err(_) => true, _ => false })
    val codecs: List<dyn Encoding> = [Hex() as dyn Encoding, Base64(Base64Alphabet.UrlSafe, false) as dyn Encoding]
    for codec in codecs { #assert(codec.decode(codec.encode(b"\0\xff"))? == b"\0\xff") }

    val digest = Sha256()
    #assert(copy(MemoryReader(b"ab"), digest)? == 2)
    val before = digest.digest()?
    digest.update(b"c")?
    #assert(before == sha256(b"ab")?)
    #assert((digest.digest()?).toHex() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")

    val random = Random(0)
    val first: UInt = 16294208416658607535
    #assert(random.nextUInt() == first)
    val other = Random(0)
    val _ = other.nextUInt()
    #assert(random.nextUInt() == other.nextUInt())
    #assert(random.below(1) == 0)
    #assert((secureBytes(37)?).size == 37)

    val uuid = Uuid.v4()?
    #assert(uuid.bytes()[6] >> 4 == 4)
    #assert(uuid.bytes()[8] >> 6 == 2)
    #assert(Uuid.parse(uuid.toString())? == uuid)
    #assert((Uuid.parse("AABBCCDD-1111-2222-3333-444455556666")?).toString() == "aabbccdd-1111-2222-3333-444455556666")

    val pattern = Regex.compile(r"(?P<word>猫+)([0-9]+)?")?
    val matches = pattern.findAll("🦊猫猫12和猫")
    #assert(matches.size == 2)
    #assert(matches[0].whole.start == 1 && matches[0].whole.end == 5)
    #assert(matches[0].groups[0].unwrap().text == "猫猫")
    #assert(matches[1].groups[1] == None)
    #assert(pattern.groupIndex("word") == Some(0))
    #assert(pattern.replaceAll("🦊猫猫12和猫", r"<\1>")? == "🦊<猫猫>和<猫>")
    #assert(match pattern.replaceAll("猫", r"\9") { Err(_) => true, _ => false })
    #assert(match Regex.compile(r"(a)\1") { Err(_) => true, _ => false })
    #assert((Regex.compile(r"\Q\C\E")?).matchesEntire(r"\C"))
    Ok({})
}
'''
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text('{"name":"test/stdlib-primitives","version":"1.0.0"}')
            (root / 'src/main.ly').write_text(source, encoding='utf-8')
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    run = subprocess.run([COMPILER, 'run', root, *flags], capture_output=True, timeout=45)
                    self.assertEqual(run.returncode, 0, run.stderr.decode())


if __name__ == '__main__':
    unittest.main()
