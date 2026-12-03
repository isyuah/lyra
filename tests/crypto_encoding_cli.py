import base64
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from tls_fixture import OPENSSL, tls_fixture


COMPILER = Path(sys.argv.pop(1)).resolve()


class CryptoEncoding(unittest.TestCase):
    def run_lyra(self, source, args=(), root=None):
        if root is None:
            with tempfile.TemporaryDirectory() as directory:
                self.run_lyra(source, args, Path(directory))
            return
        (root / 'src').mkdir()
        (root / 'lyra.json').write_text('{"name":"test/crypto-encoding","version":"1.0.0"}', encoding='ascii')
        (root / 'src/main.ly').write_text(source, encoding='utf-8')
        for flags in ([], ['--release']):
            with self.subTest(flags=flags):
                run = subprocess.run([COMPILER, 'run', root, *flags, '--', *args], capture_output=True, timeout=90)
                self.assertEqual(run.returncode, 0, (run.stdout + run.stderr).decode(errors='replace'))

    def test_radix_streams_unicode_and_binary(self):
        source = r'''
import std.encoding.{ByteOrder, EncodingErrorKind, PemBlock, RadixAlphabet, RadixCodec, UnicodeEncoding, decodeAscii85, decodeBase32, decodeBase64, decodePem, encodeAscii85, encodeBase32, encodePem, readUInt, readVarInt, readVarUInt, transcode, transcodeInto, transformStream, transformStreamAsync, writeUInt, writeVarInt, writeVarUInt}
import std.io.{BlockingReader, BlockingWriter, BufferWriter, ByteBuffer, ByteView, MemoryReader}

async fn main(): Result<Unit, Error> {
    #assert(encodeBase32(b"foobar") == "MZXW6YTBOI======")
    #assert(encodeBase32(b"fooba", hex: true) == "CPNMUOJ1")
    #assert(decodeBase32("CPNMUOJ1", hex: true)? == b"fooba")
    #assert(decodeBase32("MZXW6YQ", padded: false)? == b"foob")
    #assert(match decodeBase32("MZ======") { Err(error) => error.byteOffset == Some(1), _ => false })
    #assert(match decodeBase64("Zg==YQ==") { Err(error) => error.byteOffset == Some(4), _ => false })
    #assert(encodeAscii85(b"\0\0\0\0Hello, world!") == "EXPECTED_ASCII85")
    #assert(decodeAscii85("z\nEXPECTED_ASCII85_TAIL")? == b"\0\0\0\0Hello, world!")
    #assert(match decodeAscii85("uuuuu") { Err(_) => true, _ => false })

    val pem = encodePem(PemBlock("TEST DATA", b"\0\xff"))?
    val decoded = decodePem(pem)?
    #assert(decoded.label == "TEST DATA" && decoded.bytes == b"\0\xff")
    #assert(match decodePem("-----BEGIN A-----\nZg==\n-----END B-----\n") { Err(_) => true, _ => false })

    val workspace = ByteBuffer(32)
    val codec = RadixCodec(RadixAlphabet.Base64)
    val input = ByteView.of(b"foobar")
    #assert(codec.encodeInto(input, workspace.writable())? == 8)
    #assert(workspace.view(0, 8).snapshot()? == b"Zm9vYmFy")
    #assert(match codec.encodeInto(input, workspace.writable(0, 3)) { Err(error) => error.kind == EncodingErrorKind.OutputFull && error.produced == 3, _ => false })
    val tiny = ByteBuffer(1)
    val encoding = codec.encoder()
    val step = encoding.convert(ByteView.of(b"f"), tiny.writable())?
    #assert(step.consumed == 1 && step.produced == 0 && !step.outputFull)
    for symbol in [b"Z", b"g", b"=", b"="] {
        val tail = encoding.finish(tiny.writable())?
        #assert(tail.produced == 1)
        #assert(tiny.view().snapshot()? == symbol)
    }
    val repeated = encoding.finish(tiny.writable())?
    #assert(repeated.produced == 0 && !repeated.outputFull)
    #assert(match encoding.convert(input, tiny.writable()) { Err(error) => error.kind == EncodingErrorKind.Closed, _ => false })

    val streamOut = BufferWriter(workspace.writable())
    #assert(transformStream(codec.encoder(), MemoryReader(b"hello"), streamOut, ByteBuffer(1), ByteBuffer(1))? == 8)
    #assert(workspace.view(0, 8).snapshot()? == b"aGVsbG8=")
    val decodedOut = BufferWriter(workspace.writable())
    val count = await transformStreamAsync(codec.decoder(), BlockingReader(MemoryReader(b"aGVsbG8=")),
        BlockingWriter(decodedOut), ByteBuffer(1), ByteBuffer(1))
    #assert(count? == 5)
    #assert(workspace.view(0, 5).snapshot()? == b"hello")
    val broken = transformStream(codec.decoder(), MemoryReader(b"Zm9vYQ"), BufferWriter(workspace.writable()), ByteBuffer(1), ByteBuffer(1))
    #assert(match broken { Err(error) => error.count == 3, _ => false })

    val text = "Café 🦊\0".toBytes()
    val utf16 = transcode(text, UnicodeEncoding.Utf8, UnicodeEncoding.Utf16LE)?
    #assert(utf16.toHex() == "430061006600e90020003ed88add0000")
    val utf32 = transcode(utf16, UnicodeEncoding.Utf16LE, UnicodeEncoding.Utf32BE)?
    #assert(utf32.size == 28)
    #assert(transcodeInto(ByteView.of(utf32), workspace.writable(), UnicodeEncoding.Utf32BE, UnicodeEncoding.Utf8)? == text.size)
    #assert(workspace.view(0, text.size).snapshot()? == text)
    #assert(match transcode(b"\x3e\xd8", UnicodeEncoding.Utf16LE, UnicodeEncoding.Utf8) {
        Err(error) => error.kind == EncodingErrorKind.Truncated && error.byteOffset == Some(0), _ => false })
    #assert(match transcode(b"\xed\xa0\x80", UnicodeEncoding.Utf8, UnicodeEncoding.Utf16BE) {
        Err(error) => error.kind == EncodingErrorKind.Invalid, _ => false })

    val endian = workspace.writable(0, 4)
    writeUInt(endian, 0x12345678, 4, ByteOrder.LittleEndian)?
    #assert(endian.view().snapshot()? == b"\x78\x56\x34\x12")
    #assert(readUInt(endian.view(), 4, ByteOrder.BigEndian)? == 0x78563412)
    val unsignedMax: UInt = 18446744073709551615
    val written = writeVarUInt(workspace.writable(), unsignedMax)?
    #assert(written == 10)
    val varint = readVarUInt(workspace.view())?
    #assert(varint.value == unsignedMax && varint.consumed == 10)
    val minimum: Int = -9223372036854775808
    val _ = writeVarInt(workspace.writable(), minimum)?
    #assert((readVarInt(workspace.view())?).value == minimum)
    #assert(match readVarUInt(ByteView.of(b"\x80\0")) { Err(error) => error.kind == EncodingErrorKind.Invalid, _ => false })
    #assert(match readVarUInt(ByteView.of(b"\x80")) { Err(error) => error.kind == EncodingErrorKind.Truncated, _ => false })
    Ok({})
}
'''
        ascii85 = base64.a85encode(b'Hello, world!').decode('ascii')
        self.run_lyra(source.replace('EXPECTED_ASCII85_TAIL', ascii85).replace('EXPECTED_ASCII85', 'z' + ascii85))

    def test_legacy_character_mappings_and_bom(self):
        def literal(data):
            return 'b"' + ''.join(f'\\x{byte:02x}' for byte in data) + '"'

        variants = [('Windows1252', 'cp1252')]
        variants += [(f'Iso8859_{part}', f'iso8859_{part}') for part in range(1, 17) if part != 12]
        vectors = []
        for name, codec in variants:
            text = bytes(range(256)).decode(codec, errors='ignore')
            vectors.append((name, text.encode(codec), text.encode('utf-8')))
        for name, codec, text in [('Gbk', 'gbk', '简体中文'), ('Gb18030', 'gb18030', '简体中文🦊'),
                                  ('ShiftJis', 'shift_jis', '日本語ｶ、〜'), ('EucKr', 'euc_kr', '한글'),
                                  ('Big5', 'big5', '繁體中文')]:
            vectors.append((name, text.encode(codec), text.encode('utf-8')))
        checks = '\n    '.join(f'roundTrip(TextEncoding.{name}, {literal(encoded)}, {literal(utf8)})?'
                               for name, encoded, utf8 in vectors)
        self.run_lyra(r'''
import std.encoding.{CodecFailure, EncodingErrorKind, TextBom, TextEncoding, decodeText, detectBom, encodeText, transcode, transcodeInto, transcoder, transformStream}
import std.io.{BufferWriter, ByteBuffer, ByteView, MemoryReader}

fn roundTrip(encoding: TextEncoding, encoded: Bytes, utf8: Bytes): Result<Unit, CodecFailure> {
    #assert((decodeText(encoded, encoding)?).toBytes() == utf8)
    #assert(encodeText(utf8.toString().unwrap(), encoding)? == encoded)
    Ok({})
}

async fn main(): Result<Unit, Error> {
    TRIPS
    #assert(decodeText(b"\xfe\x59\xa6\xd9", TextEncoding.Gb18030)? == "龴︐")
    #assert(encodeText("龴︐", TextEncoding.Gb18030)? == b"\xfe\x59\xa6\xd9")
    #assert(decodeText(b"\x82\x35\x90\x37", TextEncoding.Gb18030)? == "龴")

    #assert(detectBom(b"\xff\xfe\0\0A\0\0\0") == Some(TextBom(TextEncoding.Utf32LE, 4)))
    #assert(detectBom(b"\0\0\xfe\xff") == Some(TextBom(TextEncoding.Utf32BE, 4)))
    #assert(detectBom(b"\xef\xbb\xbfA") == Some(TextBom(TextEncoding.Utf8, 3)))
    #assert(detectBom(b"\xff\xfeA\0") == Some(TextBom(TextEncoding.Utf16LE, 2)))
    #assert(detectBom(b"\xfe\xff\0A") == Some(TextBom(TextEncoding.Utf16BE, 2)))
    #assert(detectBom(b"\xef\xbb") == None && detectBom(b"A\xfe\xff") == None)
    #assert((decodeText(b"\xfe\xff\0A", TextEncoding.Utf16BE)?).toBytes() == b"\xef\xbb\xbfA")

    #assert(match decodeText(b"a\x81", TextEncoding.Windows1252) {
        Err(error) => error.kind == EncodingErrorKind.Invalid && error.byteOffset == Some(1), _ => false,
    })
    #assert(match decodeText(b"a\x81\x30\x81", TextEncoding.Gb18030) {
        Err(error) => error.kind == EncodingErrorKind.Truncated && error.byteOffset == Some(1), _ => false,
    })
    #assert(match decodeText(b"a\x81\x30\xff", TextEncoding.Gb18030) {
        Err(error) => error.kind == EncodingErrorKind.Invalid && error.byteOffset == Some(3), _ => false,
    })
    #assert(match decodeText(b"\xe2\x28", TextEncoding.Utf8) {
        Err(error) => error.kind == EncodingErrorKind.Invalid && error.byteOffset == Some(1), _ => false,
    })
    #assert(match encodeText("PREFIX🦊", TextEncoding.Gbk) {
        Err(error) => error.kind == EncodingErrorKind.Unrepresentable && error.byteOffset == Some(5000) &&
            error.produced == 5000 && error.consumed == 5004, _ => false,
    })

    val text = "中🦊".toBytes()
    val encoded = transcode(text, TextEncoding.Utf8, TextEncoding.Gb18030)?
    val workspace = ByteBuffer(text.size)
    val count = transformStream(transcoder(TextEncoding.Gb18030, TextEncoding.Utf8), MemoryReader(encoded),
        BufferWriter(workspace.writable()), ByteBuffer(1), ByteBuffer(1))?
    #assert(count == text.size && workspace.view().snapshot()? == text)
    #assert(transcodeInto(ByteView.of(encoded), workspace.writable(), TextEncoding.Gb18030, TextEncoding.Utf8)? == text.size)
    Ok({})
}
'''.replace('TRIPS', checks).replace('PREFIX', 5000 * 'x'))

    def test_digests_and_checksums(self):
        algorithms = {
            'Sha224': 'sha224', 'Sha256': 'sha256', 'Sha384': 'sha384', 'Sha512': 'sha512',
            'Sha512_224': 'sha512_224', 'Sha512_256': 'sha512_256', 'Sha3_224': 'sha3_224',
            'Sha3_256': 'sha3_256', 'Sha3_384': 'sha3_384', 'Sha3_512': 'sha3_512',
            'Blake2s256': 'blake2s', 'Blake2b512': 'blake2b',
        }
        checks = [f'#assert((digest(HashAlgorithm.{lyra}, b"abc")?).toHex() == "{hashlib.new(name, b"abc").hexdigest()}")'
                  for lyra, name in algorithms.items()]
        self.run_lyra(r'''
import std.hash.{Checksum, ChecksumAlgorithm, Digest, HashAlgorithm, checksum, digest, hasher, legacyMd5, legacySha1, sha256}
import std.io.{ByteBuffer, MemoryReader, copy}

async fn main(): Result<Unit, Error> {
    CHECKS
    val hash = hasher(HashAlgorithm.Sha256)
    val interchangeable = hash as dyn Digest
    #assert(copy(MemoryReader(b"ab"), interchangeable)? == 2)
    val storage = ByteBuffer(32)
    #assert(interchangeable.digestInto(storage.writable())? == 32)
    val previous = storage.view().snapshot()?
    #assert(previous == sha256(b"ab")?)
    hash.update(b"c")?
    #assert(interchangeable.digest()? == sha256(b"abc")?)
    #assert(storage.view().snapshot()? == previous)
    interchangeable.reset()?
    #assert(interchangeable.digest()? == sha256(b"")?)
    #assert(match interchangeable.digestInto(ByteBuffer(31).writable()) { Err(_) => true, _ => false })

    #assert(checksum(ChecksumAlgorithm.Crc32, b"123456789")? == 0xcbf43926)
    #assert(checksum(ChecksumAlgorithm.Crc32C, b"123456789")? == 0xe3069283)
    #assert(checksum(ChecksumAlgorithm.Crc64, b"123456789")? == 0x6c40df5f0b497347)
    #assert(checksum(ChecksumAlgorithm.Adler32, b"123456789")? == 0x091e01de)
    #assert(checksum(ChecksumAlgorithm.XxHash64, b"abc")? == 0x44bc2cf5ad770999)
    val sum = Checksum(ChecksumAlgorithm.XxHash64)
    val first = b"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
    val data = first + first
    #assert(copy(MemoryReader(data), sum, ByteBuffer(7))? == data.size)
    #assert(sum.value() == checksum(ChecksumAlgorithm.XxHash64, data)?)
    sum.reset()?
    #assert((sum.digest()?).toHex() == "ef46db3751d8e999")
    val md5 = legacyMd5()
    md5.update(b"abc")?
    #assert((md5.digest()?).toHex() == "900150983cd24fb0d6963f7d28e17f72")
    val sha1 = legacySha1()
    sha1.update(b"abc")?
    #assert((sha1.digest()?).toHex() == "a9993e364706816aba3e25717850c26c9cd0d89d")
    Ok({})
}
'''.replace('CHECKS', '\n    '.join(checks)))

    def test_aead_mac_and_kdf(self):
        self.run_lyra(r'''
import std.crypto.{AeadAlgorithm, CryptoErrorKind, MacDigest, ScryptParams, constantTimeEqual, hkdf, hmac, open, openInto, pbkdf2, scrypt, seal, verifyHmac}
import std.encoding.{decodeHex}
import std.io.{ByteBuffer, ByteView}

async fn main(): Result<Unit, Error> {
    val macKey = decodeHex("0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b")?
    val tag = hmac(MacDigest.Sha256, macKey, b"Hi There")?
    #assert(tag.toHex() == "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7")
    #assert(verifyHmac(MacDigest.Sha256, macKey, b"Hi There", tag)?)
    #assert(!(verifyHmac(MacDigest.Sha256, macKey, b"Bye", tag)?))
    #assert(!constantTimeEqual(tag, b""))

    val ikm = macKey + b"\x0b\x0b"
    val salt = decodeHex("000102030405060708090a0b0c")?
    val info = decodeHex("f0f1f2f3f4f5f6f7f8f9")?
    #assert((hkdf(MacDigest.Sha256, ikm, salt, info, 42)?).toHex() == "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865")
    #assert((pbkdf2(MacDigest.Sha256, b"password", b"salt", 1, 32)?).toHex() == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b")
    #assert((scrypt(b"", b"", ScryptParams(16, 1, 1, 1048576), 64)?).toHex() == "77d6576238657b203b19ca42c18a0497f16b4844e3074ae8dfdffa3fede21442fcd0069ded0948f8326a753a0fc81f17e8d3e0fb2e0d3628cf35e20c38d18906")

    val aes = AeadAlgorithm.Aes128Gcm
    val zeros = decodeHex("00000000000000000000000000000000")?
    val nonce = decodeHex("000000000000000000000000")?
    val sealed = seal(aes, zeros, nonce, zeros)?
    #assert(sealed.toHex() == "0388dace60b6a392f328c2b971b2fe78ab6e47d42cec13bdf53a67b21257bddf")
    #assert(open(aes, zeros, nonce, sealed)? == zeros)
    val destination = ByteBuffer(16)
    destination.writable().copyFrom(ByteView.of(b"unchanged buffer"))?
    val forged = sealed.slice(0..<31) + b"\0"
    #assert(match openInto(aes, zeros, nonce, forged, destination.writable()) {
        Err(error) => error.kind == CryptoErrorKind.Authentication, _ => false })
    #assert(destination.view().snapshot()? == b"unchanged buffer")

    val chacha = AeadAlgorithm.ChaCha20Poly1305
    val key = decodeHex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f")?
    val nonce2 = decodeHex("070000004041424344454647")?
    val aad = decodeHex("50515253c0c1c2c3c4c5c6c7")?
    val message = b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it."
    val cipher = seal(chacha, key, nonce2, message, associatedData: aad)?
    #assert(cipher.toHex() == "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b3692ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc3ff4def08e4b7a9de576d26586cec64b61161ae10b594f09e26a7e902ecbd0600691")
    #assert(open(chacha, key, nonce2, cipher, associatedData: aad)? == message)
    #assert(match open(chacha, key, nonce2, cipher) { Err(error) => error.kind == CryptoErrorKind.Authentication, _ => false })
    val empty = seal(chacha, key, nonce, b"")?
    #assert(open(chacha, key, nonce, empty)? == b"")
    Ok({})
}
''')

    def test_keys_and_signatures(self):
        self.run_lyra(r'''
import std.crypto.{CryptoErrorKind, KeyAlgorithm, PrivateKey, PublicKey, SignatureAlgorithm}
import std.encoding.{PemBlock, decodeHex, encodePem}

async fn main(): Result<Unit, Error> {
    val seed = decodeHex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")?
    val key = PrivateKey.fromRaw(KeyAlgorithm.Ed25519, seed)?
    val public = key.publicKey()?
    #assert((public.toRaw()?).toHex() == "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
    val signature = key.sign(SignatureAlgorithm.Ed25519, b"")?
    #assert(signature.toHex() == "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b")
    #assert(public.verify(SignatureAlgorithm.Ed25519, b"", signature)?)
    #assert(!(public.verify(SignatureAlgorithm.Ed25519, b"x", signature)?))
    val imported = PrivateKey.fromPem(key.toPem()?)?
    #assert(imported.sign(SignatureAlgorithm.Ed25519, b"")? == signature)
    #assert(match PublicKey.fromDer((public.toDer()?) + b"\0") { Err(_) => true, _ => false })

    val secret = PrivateKey.fromRaw(KeyAlgorithm.X25519, decodeHex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a")?)?
    val peer = PublicKey.fromRaw(KeyAlgorithm.X25519, decodeHex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f")?)?
    #assert((secret.agree(peer)?).toHex() == "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742")
    val lowOrder = PublicKey.fromRaw(KeyAlgorithm.X25519, decodeHex("0000000000000000000000000000000000000000000000000000000000000000")?)
    if let Ok(accepted) = lowOrder { #assert(match secret.agree(accepted) { Err(_) => true, _ => false }) }

    val rsa = PrivateKey.generate(KeyAlgorithm.Rsa, rsaBits: 2048)?
    val rsaPublic = rsa.publicKey()?
    val pss = rsa.sign(SignatureAlgorithm.RsaPssSha256, b"data")?
    #assert(rsaPublic.verify(SignatureAlgorithm.RsaPssSha256, b"data", pss)?)
    #assert(!(rsaPublic.verify(SignatureAlgorithm.RsaPssSha256, b"bad", pss)?))
    val privateDer = rsa.toPkcs1Der()?
    val publicDer = rsaPublic.toPkcs1Der()?
    val signer = PrivateKey.fromPkcs1Der(privateDer)?
    val verifier = PublicKey.fromPkcs1Der(publicDer)?
    #assert((PrivateKey.fromPem(rsa.toPkcs1Pem()?)?).toPkcs1Der()? == privateDer)
    #assert((PublicKey.fromPem(rsaPublic.toPkcs1Pem()?)?).toPkcs1Der()? == publicDer)
    val rs256 = SignatureAlgorithm.RsaPkcs1Sha256
    val signed = signer.sign(rs256, b"data")?
    #assert(verifier.verify(rs256, b"data", signed)?)
    #assert(!(verifier.verify(rs256, b"data", pss)?))
    #assert(!(verifier.verify(rs256, b"data", b"")?))
    #assert(match public.toPkcs1Der() { Err(error) => error.kind == CryptoErrorKind.Invalid, _ => false })
    #assert(match PrivateKey.fromPkcs1Der(privateDer + b"\0") { Err(_) => true, _ => false })
    #assert(match PublicKey.fromPkcs1Der(publicDer + b"\0") { Err(_) => true, _ => false })
    val wrappedPrivate = encodePem(PemBlock("RSA PRIVATE KEY", rsa.toDer()?))?
    val wrappedPublic = encodePem(PemBlock("RSA PUBLIC KEY", rsaPublic.toDer()?))?
    #assert(match PrivateKey.fromPem(wrappedPrivate) { Err(_) => true, _ => false })
    #assert(match PublicKey.fromPem(wrappedPublic) { Err(_) => true, _ => false })

    val ec = PrivateKey.generate(KeyAlgorithm.EcdsaP256)?
    val ecPublic = PublicKey.fromPem((ec.publicKey()?).toPem()?)?
    val ecdsa = ec.sign(SignatureAlgorithm.EcdsaP256Sha256, b"data")?
    #assert(ecPublic.verify(SignatureAlgorithm.EcdsaP256Sha256, b"data", ecdsa)?)
    #assert(match ecPublic.verify(SignatureAlgorithm.Ed25519, b"data", ecdsa) { Err(_) => true, _ => false })
    Ok({})
}
''')

    @unittest.skipUnless(OPENSSL, 'requires openssl to produce reference JWS signatures')
    def test_rsa_jws_interoperability(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)

            def openssl(*arguments):
                result = subprocess.run([OPENSSL, *arguments], cwd=root, capture_output=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))

            openssl('genpkey', '-algorithm', 'RSA', '-pkeyopt', 'rsa_keygen_bits:2048', '-out', 'rsa.pem')
            openssl('rsa', '-in', 'rsa.pem', '-traditional', '-out', 'rsa-private.pem')
            openssl('rsa', '-in', 'rsa.pem', '-RSAPublicKey_out', '-out', 'rsa-public.pem')
            openssl('genpkey', '-algorithm', 'RSA-PSS', '-pkeyopt', 'rsa_keygen_bits:2048',
                    '-pkeyopt', 'rsa_pss_keygen_md:sha256', '-pkeyopt', 'rsa_pss_keygen_mgf1_md:sha256',
                    '-pkeyopt', 'rsa_pss_keygen_saltlen:32', '-out', 'rsa-pss.pem')
            payload = base64.urlsafe_b64encode(b'{"sub":"lyra"}').rstrip(b'=')
            for bits in (256, 384, 512):
                header = base64.urlsafe_b64encode(f'{{"alg":"RS{bits}","typ":"JWT"}}'.encode('ascii')).rstrip(b'=')
                (root / f'input-{bits}').write_bytes(header + b'.' + payload)
                openssl('dgst', f'-sha{bits}', '-sigopt', 'rsa_padding_mode:pkcs1', '-sign', 'rsa-private.pem',
                        '-out', f'signature-{bits}', f'input-{bits}')

            self.run_lyra(r'''
import std.crypto.{CryptoErrorKind, PrivateKey, PublicKey, SignatureAlgorithm}
import std.io.{readBytes, readFile}
import std.os.{args}

async fn main(): Result<Unit, Error> {
    val paths = args()?
    val directory = paths[0] + "/"
    val key = PrivateKey.fromPem(readFile(directory + "rsa-private.pem")?)?
    val public = PublicKey.fromPem(readFile(directory + "rsa-public.pem")?)?
    val pssKey = PrivateKey.fromPem(readFile(directory + "rsa-pss.pem")?)?
    val pssPublic = pssKey.publicKey()?
    val algorithms = [SignatureAlgorithm.RsaPkcs1Sha256, SignatureAlgorithm.RsaPkcs1Sha384, SignatureAlgorithm.RsaPkcs1Sha512]
    val sizes = [256, 384, 512]
    for index in 0..<sizes.size {
        val bits = sizes[index]
        val algorithm = algorithms[index]
        val input = readBytes(directory + "input-${bits}")?
        val signature = readBytes(directory + "signature-${bits}")?
        #assert(key.sign(algorithm, input)? == signature)
        #assert(public.verify(algorithm, input, signature)?)
        #assert(!(public.verify(algorithm, input + b"x", signature)?))
        #assert(match pssKey.sign(algorithm, input) { Err(error) => error.kind == CryptoErrorKind.Invalid, _ => false })
        #assert(match pssPublic.verify(algorithm, input, signature) { Err(error) => error.kind == CryptoErrorKind.Invalid, _ => false })
    }
    val ps256 = SignatureAlgorithm.RsaPssSha256
    #assert(pssPublic.verify(ps256, b"data", pssKey.sign(ps256, b"data")?)?)
    #assert(match pssKey.toPkcs1Der() { Err(error) => error.kind == CryptoErrorKind.Invalid, _ => false })
    #assert(match pssPublic.toPkcs1Der() { Err(error) => error.kind == CryptoErrorKind.Invalid, _ => false })
    Ok({})
}
''', (root,), root)

    @unittest.skipUnless(OPENSSL, 'requires openssl to generate a local CA fixture')
    def test_certificate_round_trip_and_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            ca, server, _ = tls_fixture(root / 'pki')
            self.run_lyra(r'''
import std.crypto.{Certificate, CertificateChain, CertificateIdentity, KeyAlgorithm, TrustStore}
import std.io.{readFile}
import std.os.{args}

async fn main(): Result<Unit, Error> {
    val paths = args()?
    val ca = Certificate.fromPem(readFile(paths[0])?)?
    val leaf = Certificate.fromPem(readFile(paths[1])?)?
    #assert((leaf.publicKey()?).algorithm() == KeyAlgorithm.Rsa)
    val clone = Certificate.fromPem(leaf.toPem()?)?
    #assert(clone.toDer()? == leaf.toDer()?)
    val trust = TrustStore.empty()?
    val intermediates = CertificateChain.empty()?
    #assert(!(trust.verify(clone, intermediates)?))
    trust.addRoot(ca)?
    #assert(trust.verify(clone, intermediates, identity: Some(CertificateIdentity.Dns("localhost")))?)
    #assert(!(trust.verify(clone, intermediates, identity: Some(CertificateIdentity.Dns("example.invalid")))?))
    #assert(!(trust.verify(clone, intermediates, unixSeconds: Some(0))?))
    Ok({})
}
''', (ca, server), root)


if __name__ == '__main__':
    unittest.main()
