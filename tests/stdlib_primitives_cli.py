from pathlib import Path
import os
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv.pop(1)).resolve()


class StandardLibraryPrimitives(unittest.TestCase):
    def test_live_gc_stats_without_exit_profiling(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'lyra.json').write_text('{"name":"test/live-gc","version":"0.1.0"}', encoding='utf-8')
            (root / 'src').mkdir()
            (root / 'src/main.ly').write_text(r'''
import std.gc.{stats}
import std.io.{ByteBuffer}

async fn main(): Unit {
    val before = stats()
    val handle = parallel { ByteBuffer(131072) }
    val bytes = await handle
    gcCollect()
    val after = stats()
    #assert(bytes.capacity == 131072)
    #assert(after.allocatedBytes >= before.allocatedBytes + 131072)
    #assert(after.heapBytes >= after.heapFreeBytes && after.heapBytes > 0)
    #assert(after.collections > before.collections)
    #assert(after.totalPauseNanoseconds >= after.maxPauseNanoseconds && after.maxPauseNanoseconds > 0)
    if let Some(generations) = after.generations {
        #assert(generations.majorCollections > 0)
        #assert(generations.minorCollections + generations.majorCollections == after.collections)
    }
}
''', encoding='utf-8')
            env = {**os.environ, 'LYRA_GC_STATS': '0'}
            result = subprocess.run([COMPILER, 'run', root], env=env, capture_output=True, timeout=45)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertNotIn(b'LYRA_GC_STATS', result.stderr)

    def test_primitives(self):
        source = r'''
import std.encoding.{Base64, Base64Alphabet, Encoding, Hex, encodeBase64, decodeBase64, encodeHex, decodeHex}
import std.collections.{ListOps}
import std.decimal.{Decimal, RoundingMode}
import std.hash.{Sha256, sha256}
import std.io.{ByteBuffer, copy, MemoryReader}
import std.math.{BigInt, BigIntError, gcd, leadingZeros, lcm, log2, populationCount, pow, rotateLeft, sqrt, trailingZeros}
import std.rand.{Random, choose, sample, secureBytes, shuffleInPlace}
import std.regex.{Regex}
import std.text.{BytesOps, FloatStyle, NormalizationForm, StringBuilder, StringOps, UnicodeCategory, caseFold, formatFloat, formatInt, formatUInt, graphemes, isUnicodeWhitespace, normalize, simpleLowercase, simpleUppercase, unicodeCategory, unicodeVersion}
import std.uuid.{Uuid, UuidVariant, jsonCodecUuid}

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
    #assert(random.intRange(-23, -22) == -23)
    #assert(random.range(7, 8) == 7)
    val widest = random.intRange(-9223372036854775808, 9223372036854775807)
    #assert(widest < 9223372036854775807)
    val fractional = random.nextFloat64()
    #assert(fractional >= 0.0 && fractional < 1.0)
    val values = [0, 1, 2, 3, 4]
    #assert(choose(Random(91), values) == choose(Random(91), FrozenList<Int>(values)))
    val baseline = FrozenList<Int>(values)
    val sampled = sample(Random(13), values, 5)
    #assert(FrozenList<Int>(sampled) == FrozenList<Int>(sample(Random(13), values, 5)))
    for item in baseline { #assert(sampled.any { it == item }) }
    #assert(FrozenList<Int>(values) == baseline)
    shuffleInPlace(Random(19), values)
    for item in baseline { #assert(values.any { it == item }) }

    val uuid = Uuid.v4()?
    #assert(uuid.bytes()[6] >> 4 == 4)
    #assert(uuid.bytes()[8] >> 6 == 2)
    #assert(Uuid.parse(uuid.toString())? == uuid)
    #assert((Uuid.parse("AABBCCDD-1111-2222-3333-444455556666")?).toString() == "aabbccdd-1111-2222-3333-444455556666")
    val dns = Uuid.parse("6ba7b810-9dad-11d1-80b4-00c04fd430c8")?
    val named = Uuid.v5(dns, b"www.example.com")?
    #assert(named.toString() == "2ed6657d-e927-568b-95e1-2665a8aea6a2")
    val timestamp = 0x017f22e279b0
    val sorted = Uuid.v7At(timestamp)?
    #assert(sorted.toString().startsWith("017f22e2-79b0-7"))
    #assert(sorted.variant() == UuidVariant.Rfc9562)
    #assert(sorted.unixMilliseconds() == Some(timestamp))
    #assert(sorted.unixMilliseconds() != uuid.unixMilliseconds())
    val uuidBuffer = ByteBuffer(20)
    sorted.writeTo(uuidBuffer.writable(2, 18))?
    #assert(Uuid.fromView(uuidBuffer.view(2, 18))? == sorted)
    val codec = jsonCodecUuid()
    #assert(codec.decode(codec.encode(sorted)).unwrap() == sorted)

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
    val lazyMatches = pattern.findMatches("🦊猫猫12和猫")
    val iter = lazyMatches.iterator()
    #assert(iter.next().unwrap().whole.start == 1)
    #assert(iter.next().unwrap().whole.start == 6)
    #assert(iter.next() == None)
    #assert(lazyMatches.iterator().next().unwrap().whole.end == 5)
    #assert(pattern.replaceFirst("🦊猫12和猫", r"<\1>")? == "🦊<猫>和猫")
    #assert(pattern.replaceLiteral("🦊猫12和猫", r"\1", limit: 1) == "🦊" + r"\1" + "和猫")
    #assert(pattern.replaceWith("🦊猫12和猫", (found) => { "<" + found.whole.text + ">" }) == "🦊<猫12>和<猫>")
    val separator = Regex.literal(".*")?
    #assert(FrozenList<String>(separator.split("a.*b.*", limit: 2)) == FrozenList<String>(["a", "b.*"]))
    #assert(FrozenList<String>(separator.split(".*a.*")) == FrozenList<String>(["", "a", ""]))
    val zero = Regex.compile("")?
    val after = zero.findMatches("猫").iterator()
    #assert(after.next().unwrap().whole.start == 0)
    #assert(after.next().unwrap().whole.start == 1)
    #assert(after.next() == None)

    val text = StringBuilder(4)
    text.append("猫")
    text.append('\0')
    val snap = text.toString()
    #assert(text.byteSize() == 4)
    text.clear()
    text.append('狐')
    #assert(snap == "猫\0" && text.toString() == "狐")
    #assert(b"\xff\0a\0a".indexOf(b"\0a", start: 2) == Some(3))
    #assert(b"aaaa".lastIndexOf(b"aa") == Some(2))
    #assert(b"\xff\0".startsWith(b"\xff") && b"\xff\0".endsWith(b"\0"))
    val unsignedMax: UInt = 18446744073709551615
    #assert("ffffffffffffffff".parseUInt(16).unwrap() == unsignedMax)
    #assert("18446744073709551616".parseUInt().toOption() == None)
    #assert(formatUInt(unsignedMax, 16) == "ffffffffffffffff")
    #assert(formatInt(-9223372036854775808, 16) == "-8000000000000000")
    #assert(formatFloat(2.5, FloatStyle.Fixed, Some(3)) == "2.500")
    #assert(unicodeVersion() != "")
    #assert(normalize("e\u{301}\0") == "é\0")
    #assert(normalize("é", NormalizationForm.Nfd) == "e\u{301}")
    #assert(normalize("½", NormalizationForm.Nfkc) == "1⁄2")
    #assert(caseFold("Straße Σς İ\0") == "strasse σσ i\u{307}\0")
    #assert(simpleUppercase("élan") == "ÉLAN" && simpleLowercase("ÉLAN") == "élan")
    #assert(unicodeCategory('é') == UnicodeCategory.Ll && unicodeCategory('\u{301}') == UnicodeCategory.Mn)
    #assert(isUnicodeWhitespace('\u{202f}') && !isUnicodeWhitespace('\u{200b}'))
    val clusters = graphemes("e\u{301}🇨🇦🇯🇵👩‍💻\r\n").iterator()
    val accent = clusters.next().unwrap()
    #assert(accent.text == "e\u{301}" && accent.start == 0 && accent.end == 2)
    #assert(clusters.next().unwrap().text == "🇨🇦")
    #assert(clusters.next().unwrap().text == "🇯🇵")
    #assert(clusters.next().unwrap().text == "👩‍💻")
    #assert(clusters.next().unwrap().text == "\r\n" && clusters.next() == None)

    #assert(sqrt(9.0) == 3.0 && sqrt(-1.0).isNaN())
    #assert(pow(3.0, 4.0) == 81.0 && log2(32.0) == 5.0)
    #assert(rotateLeft(1, -1) == 0x8000000000000000)
    #assert(populationCount(unsignedMax) == 64 && leadingZeros(0) == 64 && trailingZeros(8) == 3)
    #assert(gcd(90, 15) == 15 && lcm(4, 6) == Some(12))
    #assert(lcm(unsignedMax, 2) == None)

    val integer = BigInt.parse("+00018446744073709551616")?
    #assert(integer > BigInt.fromUInt(unsignedMax))
    #assert((integer.multiply(BigInt.fromInt(-2))?).toString() == "-36893488147419103232")
    #assert((BigInt.fromInt(-17).divide(BigInt.fromInt(5))?).toString() == "-3")
    #assert((BigInt.fromInt(-17).remainder(BigInt.fromInt(5))?).toString() == "-2")
    #assert((BigInt.fromInt(-27).gcd(BigInt.fromInt(6))?).toString() == "3")
    #assert(match integer.divide(BigInt.fromInt(0)) { Err(BigIntError.DivisionByZero) => true, _ => false })

    val one = Decimal.parse("1.00")?
    val oneShort = Decimal.parse("1.0")?
    #assert(one != oneShort && one.sameValue(oneShort) && one > oneShort)
    val third = Decimal.parse("3")?
    #assert((one.add(Decimal.parse("0.009")?)?).toString() == "1.009")
    #assert((one.subtract(Decimal.parse("3.109")?)?).toString() == "-2.109")
    #assert((one.multiply(oneShort)?).toString() == "1.000")
    #assert(match one.divide(third, 2) { Err(_) => true, _ => false })
    #assert((one.divide(third, 2, RoundingMode.HalfEven)?).toString() == "0.33")
    #assert(((Decimal.parse("2.5")?).rescale(0, RoundingMode.HalfEven)?).toString() == "2")
    #assert(((Decimal.parse("-3.5")?).rescale(0, RoundingMode.HalfEven)?).toString() == "-4")
    #assert(((Decimal.parse("-0.1")?).rescale(0, RoundingMode.Floor)?).toString() == "-1")
    #assert(((Decimal.parse("-0.1")?).rescale(0, RoundingMode.Ceiling)?).toString() == "0")
    val huge = Decimal.fromParts("42", -9223372036854775808)?
    #assert(huge > one)
    #assert(match huge.multiply(huge) { Err(_) => true, _ => false })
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
