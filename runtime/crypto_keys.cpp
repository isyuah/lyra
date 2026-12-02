#include "crypto_keys.h"

#include <array>
#include <climits>
#include <memory>
#include <openssl/objects.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

using namespace lyraRuntime::crypto;

namespace {

using Pkey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using KeyContext = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using DigestContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
using Pkcs8 = std::unique_ptr<PKCS8_PRIV_KEY_INFO, decltype(&PKCS8_PRIV_KEY_INFO_free)>;

KeyKind keyKind(EVP_PKEY* input) {
    if (EVP_PKEY_is_a(input, "ED25519")) return KeyKind::Ed25519;
    if (EVP_PKEY_is_a(input, "X25519")) return KeyKind::X25519;
    if (EVP_PKEY_is_a(input, "RSA") || EVP_PKEY_is_a(input, "RSA-PSS")) return KeyKind::Rsa;
    if (!EVP_PKEY_is_a(input, "EC")) return KeyKind::Unsupported;
    char name[32];
    if (EVP_PKEY_get_group_name(input, name, sizeof(name), nullptr) != 1) return KeyKind::Unsupported;
    switch (OBJ_txt2nid(name)) {
        case NID_X9_62_prime256v1: return KeyKind::EcdsaP256;
        case NID_secp384r1: return KeyKind::EcdsaP384;
        case NID_secp521r1: return KeyKind::EcdsaP521;
        default: return KeyKind::Unsupported;
    }
}

const char* rawKind(KeyKind kind) {
    switch (kind) {
        case KeyKind::Ed25519: return "ED25519";
        case KeyKind::X25519: return "X25519";
        default: return nullptr;
    }
}

const char* ecGroup(KeyKind kind) {
    switch (kind) {
        case KeyKind::EcdsaP256: return "prime256v1";
        case KeyKind::EcdsaP384: return "secp384r1";
        case KeyKind::EcdsaP521: return "secp521r1";
        default: return nullptr;
    }
}

bool rsaLength(int64_t bits) { return bits >= 2048 && bits <= 8192; }

bool check(EVP_PKEY* input, KeyKind kind, bool privateKey) {
    if (kind == KeyKind::Unsupported || (kind == KeyKind::Rsa && !rsaLength(EVP_PKEY_get_bits(input)))) return false;
    KeyContext context(EVP_PKEY_CTX_new_from_pkey(nullptr, input, nullptr), EVP_PKEY_CTX_free);
    return context && (privateKey ? EVP_PKEY_pairwise_check(context.get()) : EVP_PKEY_public_check(context.get())) == 1;
}

int encodePkcs1(const EVP_PKEY* value, bool privateKey, unsigned char** output) {
    return privateKey ? i2d_PrivateKey(value, output) : i2d_PublicKey(value, output);
}

struct Signature {
    KeyKind kind;
    int64_t digestIndex;
    int rsaPadding = 0;
};

Signature signature(int64_t algorithm) {
    switch (algorithm) {
        case 0: return {KeyKind::Ed25519, -1};
        case 1: return {KeyKind::Rsa, 0, RSA_PKCS1_PSS_PADDING};
        case 2: return {KeyKind::Rsa, 1, RSA_PKCS1_PSS_PADDING};
        case 3: return {KeyKind::Rsa, 2, RSA_PKCS1_PSS_PADDING};
        case 4: return {KeyKind::EcdsaP256, 0};
        case 5: return {KeyKind::EcdsaP384, 1};
        case 6: return {KeyKind::EcdsaP521, 2};
        case 7: return {KeyKind::Rsa, 0, RSA_PKCS1_PADDING};
        case 8: return {KeyKind::Rsa, 1, RSA_PKCS1_PADDING};
        case 9: return {KeyKind::Rsa, 2, RSA_PKCS1_PADDING};
        default: return {KeyKind::Unsupported, -1};
    }
}

bool supportsSignature(const Key* handle, const Signature& scheme) {
    return handle->kind == scheme.kind &&
        (scheme.rsaPadding != RSA_PKCS1_PADDING || EVP_PKEY_is_a(handle->value, "RSA"));
}

bool signatureParameters(EVP_PKEY_CTX* context, int rsaPadding, const EVP_MD* md) {
    if (rsaPadding == 0) return true;
    if (EVP_PKEY_CTX_set_rsa_padding(context, rsaPadding) != 1) return false;
    return rsaPadding != RSA_PKCS1_PSS_PADDING ||
        (EVP_PKEY_CTX_set_rsa_mgf1_md(context, md) == 1 &&
         EVP_PKEY_CTX_set_rsa_pss_saltlen(context, RSA_PSS_SALTLEN_DIGEST) == 1);
}

}

Key* lyraRuntime::crypto::key(EVP_PKEY* owned, bool privateKey) {
    Pkey value(owned, EVP_PKEY_free);
    if (!value) return nullptr;
    const auto kind = keyKind(value.get());
    if (!check(value.get(), kind, privateKey)) return nullptr;
    auto* handle = ::new (lyraGcAllocAtomic(sizeof(Key))) Key{value.release(), kind};
    lyraRuntime::GcNativeRoots roots(handle);
    lyraGcFinalizeUnordered(handle, [](void* object, void*) { EVP_PKEY_free(static_cast<Key*>(object)->value); });
    return handle;
}

extern "C" Key* lyraCryptoRawKey(int64_t algorithm, uint8_t privateKey, const void* input) {
    const auto* name = rawKind(static_cast<KeyKind>(algorithm));
    if (!name || lyraStringLength(input) != 32) return nullptr;
    auto* value = privateKey ? EVP_PKEY_new_raw_private_key_ex(nullptr, name, nullptr, bytes(input), 32)
                             : EVP_PKEY_new_raw_public_key_ex(nullptr, name, nullptr, bytes(input), 32);
    return key(value, privateKey);
}

extern "C" Key* lyraCryptoGenerateKey(int64_t algorithm, int64_t rsaBits) {
    const auto kind = static_cast<KeyKind>(algorithm);
    const auto* name = rawKind(kind);
    const auto* group = ecGroup(kind);
    if (kind == KeyKind::Rsa && rsaLength(rsaBits)) name = "RSA";
    if (group) name = "EC";
    if (!name) return nullptr;
    KeyContext context(EVP_PKEY_CTX_new_from_name(nullptr, name, nullptr), EVP_PKEY_CTX_free);
    if (!context || EVP_PKEY_keygen_init(context.get()) != 1) return nullptr;
    if (kind == KeyKind::Rsa && EVP_PKEY_CTX_set_rsa_keygen_bits(context.get(), static_cast<int>(rsaBits)) != 1) return nullptr;
    if (group && EVP_PKEY_CTX_set_group_name(context.get(), group) != 1) return nullptr;
    EVP_PKEY* generated = nullptr;
    {
        [[maybe_unused]] lyraRuntime::GcBlocking blocked;
        if (EVP_PKEY_keygen(context.get(), &generated) != 1) {
            EVP_PKEY_free(generated);
            return nullptr;
        }
    }
    return key(generated, true);
}

extern "C" Key* lyraCryptoDecodeKey(uint8_t privateKey, const void* input) {
    const auto size = lyraStringLength(input);
    if (!size || size > LONG_MAX) return nullptr;
    const auto* cursor = bytes(input);
    const auto* end = cursor + size;
    Pkey value(nullptr, EVP_PKEY_free);
    if (privateKey) {
        Pkcs8 info(d2i_PKCS8_PRIV_KEY_INFO(nullptr, &cursor, static_cast<long>(size)), PKCS8_PRIV_KEY_INFO_free);
        if (info) value.reset(EVP_PKCS82PKEY(info.get()));
    } else value.reset(d2i_PUBKEY(nullptr, &cursor, static_cast<long>(size)));
    if (cursor != end) return nullptr;
    return key(value.release(), privateKey);
}

extern "C" Data* lyraCryptoEncodeKey(const Key* handle, uint8_t privateKey) {
    Pkcs8 info(privateKey ? EVP_PKEY2PKCS8(handle->value) : nullptr, PKCS8_PRIV_KEY_INFO_free);
    if (privateKey && !info) return result(Backend);
    const auto size = privateKey ? i2d_PKCS8_PRIV_KEY_INFO(info.get(), nullptr) : i2d_PUBKEY(handle->value, nullptr);
    if (size <= 0) return result(Backend);
    Scratch output(size);
    auto* cursor = output.data();
    const auto written = privateKey ? i2d_PKCS8_PRIV_KEY_INFO(info.get(), &cursor) : i2d_PUBKEY(handle->value, &cursor);
    if (written != size) return result(Backend);
    return result(Ok, lyraStringFromBytes(reinterpret_cast<const char*>(output.data()), output.size()));
}

extern "C" Key* lyraCryptoDecodePkcs1Key(uint8_t privateKey, const void* input) {
    const auto size = lyraStringLength(input);
    if (!size || size > LONG_MAX) return nullptr;
    const auto* data = bytes(input);
    const auto* cursor = data;
    Pkey value(privateKey ? d2i_PrivateKey(EVP_PKEY_RSA, nullptr, &cursor, static_cast<long>(size))
                          : d2i_PublicKey(EVP_PKEY_RSA, nullptr, &cursor, static_cast<long>(size)), EVP_PKEY_free);
    if (!value || cursor != data + size || !EVP_PKEY_is_a(value.get(), "RSA")) return nullptr;

    // The EVP decoder also accepts wrapped keys. Require the canonical PKCS#1 encoding.
    const auto encodedSize = encodePkcs1(value.get(), privateKey, nullptr);
    if (encodedSize <= 0 || static_cast<std::size_t>(encodedSize) != size) return nullptr;
    Scratch encoded(encodedSize);
    auto* output = encoded.data();
    if (encodePkcs1(value.get(), privateKey, &output) != encodedSize ||
        CRYPTO_memcmp(encoded.data(), data, size) != 0) return nullptr;
    return key(value.release(), privateKey);
}

extern "C" Data* lyraCryptoEncodePkcs1Key(const Key* handle, uint8_t privateKey) {
    if (!EVP_PKEY_is_a(handle->value, "RSA")) return result(Invalid);
    const auto size = encodePkcs1(handle->value, privateKey, nullptr);
    if (size <= 0) return result(Backend);
    Scratch output(size);
    auto* cursor = output.data();
    if (encodePkcs1(handle->value, privateKey, &cursor) != size) return result(Backend);
    return result(Ok, lyraStringFromBytes(reinterpret_cast<const char*>(output.data()), output.size()));
}

extern "C" Data* lyraCryptoRawPublicKey(const Key* handle) {
    if (!rawKind(handle->kind)) return result(Invalid);
    std::array<unsigned char, 32> output;
    auto size = output.size();
    if (EVP_PKEY_get_raw_public_key(handle->value, output.data(), &size) != 1 || size != output.size()) return result(Backend);
    return result(Ok, lyraStringFromBytes(reinterpret_cast<const char*>(output.data()), size));
}

extern "C" int64_t lyraCryptoKeyType(const Key* handle) { return static_cast<int64_t>(handle->kind); }

extern "C" Data* lyraCryptoSign(const Key* handle, int64_t algorithm, const void* message) {
    const auto scheme = signature(algorithm);
    if (!supportsSignature(handle, scheme)) return result(Invalid);
    const auto* md = digest(scheme.digestIndex);
    DigestContext context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    EVP_PKEY_CTX* parameters = nullptr;
    if (!context || EVP_DigestSignInit(context.get(), &parameters, md, nullptr, handle->value) != 1 ||
        !signatureParameters(parameters, scheme.rsaPadding, md)) return result(Backend);
    std::size_t size = 0;
    if (EVP_DigestSign(context.get(), nullptr, &size, bytes(message), lyraStringLength(message)) != 1) return result(Backend);
    Scratch output(size);
    if (EVP_DigestSign(context.get(), output.data(), &size, bytes(message), lyraStringLength(message)) != 1) return result(Backend);
    return result(Ok, lyraStringFromBytes(reinterpret_cast<const char*>(output.data()), size));
}

extern "C" int64_t lyraCryptoVerify(const Key* handle, int64_t algorithm, const void* message, const void* signedMessage) {
    const auto scheme = signature(algorithm);
    if (!supportsSignature(handle, scheme)) return Invalid;
    const auto* md = digest(scheme.digestIndex);
    DigestContext context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    EVP_PKEY_CTX* parameters = nullptr;
    if (!context || EVP_DigestVerifyInit(context.get(), &parameters, md, nullptr, handle->value) != 1 ||
        !signatureParameters(parameters, scheme.rsaPadding, md)) return Backend;
    return EVP_DigestVerify(context.get(), bytes(signedMessage), lyraStringLength(signedMessage),
        bytes(message), lyraStringLength(message)) == 1 ? Ok : Authentication;
}

extern "C" Data* lyraCryptoX25519(const Key* secret, const Key* peer) {
    if (secret->kind != KeyKind::X25519 || peer->kind != KeyKind::X25519) return result(Invalid);
    KeyContext context(EVP_PKEY_CTX_new_from_pkey(nullptr, secret->value, nullptr), EVP_PKEY_CTX_free);
    if (!context || EVP_PKEY_derive_init(context.get()) != 1) return result(Backend);
    if (EVP_PKEY_derive_set_peer(context.get(), peer->value) != 1) return result(Invalid);
    Scratch shared(32);
    auto size = shared.size();
    std::array<unsigned char, 32> zero{};
    if (EVP_PKEY_derive(context.get(), shared.data(), &size) != 1 || size != shared.size() ||
        CRYPTO_memcmp(shared.data(), zero.data(), size) == 0) return result(Authentication);
    return result(Ok, lyraStringFromBytes(reinterpret_cast<const char*>(shared.data()), size));
}
