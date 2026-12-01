#include "byte_buffer.h"
#include "crypto.h"

#include <array>
#include <climits>
#include <cstring>
#include <memory>
#include <openssl/core_names.h>
#include <openssl/kdf.h>
#include <openssl/params.h>

using namespace lyraRuntime::crypto;

namespace {

const EVP_CIPHER* cipher(int64_t index) {
    switch (index) {
        case 0: return EVP_aes_128_gcm();
        case 1: return EVP_aes_256_gcm();
        case 2: return EVP_chacha20_poly1305();
        default: return nullptr;
    }
}

constexpr std::size_t tagSize = 16;
constexpr std::size_t nonceSize = 12;

Status aead(const EVP_CIPHER* algorithm, bool seal, const void* key, const void* nonce, const void* aad,
    const void* input, unsigned char* output, std::size_t size) {
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!context || EVP_CipherInit_ex(context.get(), algorithm, nullptr, bytes(key), bytes(nonce), seal) != 1) return Backend;
    auto* tag = seal ? output + size : const_cast<unsigned char*>(bytes(input) + size);
    if (!seal && EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_AEAD_SET_TAG, tagSize, tag) != 1) return Backend;
    int block = 0;
    if (EVP_CipherUpdate(context.get(), nullptr, &block, bytes(aad), static_cast<int>(lyraStringLength(aad))) != 1 ||
        EVP_CipherUpdate(context.get(), output, &block, bytes(input), static_cast<int>(size)) != 1) return Backend;
    int tail = 0;
    if (EVP_CipherFinal_ex(context.get(), output + block, &tail) != 1) return seal ? Backend : Authentication;
    if (static_cast<std::size_t>(block + tail) != size) return Backend;
    if (seal && EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_AEAD_GET_TAG, tagSize, tag) != 1) return Backend;
    return Ok;
}

}

extern "C" uint8_t lyraCryptoEqual(const void* expected, const void* actual) {
    const auto size = lyraStringLength(expected);
    return size == lyraStringLength(actual) && CRYPTO_memcmp(bytes(expected), bytes(actual), size) == 0;
}

extern "C" int64_t lyraCryptoHmac(int64_t algorithm, const void* key, const void* message, const LyraByteSlice* destination) {
    const auto* md = digest(algorithm);
    if (!md) return Invalid;
    const auto size = static_cast<std::size_t>(EVP_MD_get_size(md));
    if (destination->size < size) return OutputFull;
    lyraRuntime::BufferLease output(*destination, true);
    if (!output) return Busy;
    std::array<unsigned char, EVP_MAX_MD_SIZE> mac;
    std::size_t produced = 0;
    if (!EVP_Q_mac(nullptr, "HMAC", nullptr, EVP_MD_get0_name(md), nullptr, bytes(key), lyraStringLength(key),
            bytes(message), lyraStringLength(message), mac.data(), mac.size(), &produced) || size != produced) return Backend;
    std::memcpy(output.writableData(), mac.data(), size);
    return Ok;
}

extern "C" int64_t lyraCryptoHkdf(int64_t algorithm, const void* key, const void* salt, const void* info,
    const LyraByteSlice* destination) {
    const auto* md = digest(algorithm);
    if (!md || destination->size > static_cast<std::size_t>(EVP_MD_get_size(md)) * 255) return Invalid;
    lyraRuntime::BufferLease output(*destination, true);
    if (!output) return Busy;
    if (!destination->size) return Ok;
    std::unique_ptr<EVP_KDF, decltype(&EVP_KDF_free)> kdf(EVP_KDF_fetch(nullptr, "HKDF", nullptr), EVP_KDF_free);
    std::unique_ptr<EVP_KDF_CTX, decltype(&EVP_KDF_CTX_free)> context(kdf ? EVP_KDF_CTX_new(kdf.get()) : nullptr, EVP_KDF_CTX_free);
    if (!context) return Backend;
    const OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, const_cast<char*>(EVP_MD_get0_name(md)), 0),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, const_cast<unsigned char*>(bytes(key)), lyraStringLength(key)),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, const_cast<unsigned char*>(bytes(salt)), lyraStringLength(salt)),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, const_cast<unsigned char*>(bytes(info)), lyraStringLength(info)),
        OSSL_PARAM_construct_end(),
    };
    Scratch derived(destination->size);
    if (EVP_KDF_derive(context.get(), derived.data(), derived.size(), parameters) != 1) return Backend;
    std::memcpy(output.writableData(), derived.data(), derived.size());
    return Ok;
}

extern "C" int64_t lyraCryptoPbkdf2(int64_t algorithm, const void* password, const void* salt,
    int64_t iterations, const LyraByteSlice* destination) {
    const auto* md = digest(algorithm);
    if (!md || iterations <= 0 || iterations > INT_MAX || lyraStringLength(password) > INT_MAX ||
        lyraStringLength(salt) > INT_MAX || destination->size > INT_MAX || !destination->size) return Invalid;
    lyraRuntime::GcNativeRoots roots(password, salt, destination);
    lyraRuntime::BufferLease output(*destination, true);
    if (!output) return Busy;
    Scratch derived(destination->size);
    const auto* pass = lyraStringBytes(password);
    const auto passSize = static_cast<int>(lyraStringLength(password));
    const auto* saltBytes = bytes(salt);
    const auto saltSize = static_cast<int>(lyraStringLength(salt));
    {
        [[maybe_unused]] lyraRuntime::GcBlocking blocked;
        if (PKCS5_PBKDF2_HMAC(pass, passSize, saltBytes, saltSize, static_cast<int>(iterations), md,
                static_cast<int>(derived.size()), derived.data()) != 1) return Backend;
    }
    std::memcpy(output.writableData(), derived.data(), derived.size());
    return Ok;
}

extern "C" int64_t lyraCryptoScrypt(const void* password, const void* salt,
    uint64_t n, uint64_t r, uint64_t p, uint64_t maxMemory, const LyraByteSlice* destination) {
    if (n <= 1 || (n & (n - 1)) || !r || !p || !maxMemory || !destination->size) return Invalid;
    lyraRuntime::GcNativeRoots roots(password, salt, destination);
    lyraRuntime::BufferLease output(*destination, true);
    if (!output) return Busy;
    Scratch derived(destination->size);
    const auto* pass = lyraStringBytes(password);
    const auto passSize = lyraStringLength(password);
    const auto* saltBytes = bytes(salt);
    const auto saltSize = lyraStringLength(salt);
    {
        [[maybe_unused]] lyraRuntime::GcBlocking blocked;
        if (EVP_PBE_scrypt(pass, passSize, saltBytes, saltSize, n, r, p, maxMemory,
                derived.data(), derived.size()) != 1) return Backend;
    }
    std::memcpy(output.writableData(), derived.data(), derived.size());
    return Ok;
}

extern "C" int64_t lyraCryptoAead(int64_t algorithm, uint8_t seal, const void* key, const void* nonce,
    const void* aad, const void* input, const LyraByteSlice* destination) {
    const auto* implementation = cipher(algorithm);
    if (!implementation || lyraStringLength(key) != static_cast<std::size_t>(EVP_CIPHER_get_key_length(implementation)) ||
        lyraStringLength(nonce) != nonceSize || lyraStringLength(aad) > INT_MAX) return Invalid;
    const auto length = lyraStringLength(input);
    if (!seal && length < tagSize) return Authentication;
    const auto messageSize = seal ? length : length - tagSize;
    if (messageSize > INT_MAX) return Invalid;
    const auto outputSize = seal ? messageSize + tagSize : messageSize;
    if (outputSize > destination->size) return OutputFull;
    lyraRuntime::BufferLease output(*destination, true);
    if (!output) return Busy;
    Scratch staged(messageSize + tagSize);
    const auto status = aead(implementation, seal, key, nonce, aad, input, staged.data(), messageSize);
    if (status != Ok) return status;
    std::memcpy(output.writableData(), staged.data(), outputSize);
    return Ok;
}

extern "C" int64_t lyraCryptoDataStatus(const Data* data) { return data->status; }
extern "C" const void* lyraCryptoDataValue(const Data* data) { return data->value; }
