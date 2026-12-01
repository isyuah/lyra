#include "byte_buffer.h"
#include "locks.h"
#include "managed.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <new>
#include <openssl/evp.h>

namespace {

constexpr std::array names{"SHA2-224", "SHA2-256", "SHA2-384", "SHA2-512", "SHA2-512/224", "SHA2-512/256",
    "SHA3-224", "SHA3-256", "SHA3-384", "SHA3-512", "BLAKE2S-256", "BLAKE2B-512", "MD5", "SHA1"};

struct Hasher {
    uv_mutex_t mutex;
    EVP_MD* algorithm{};
    EVP_MD_CTX* context{};
    bool failed{};
};

}

extern "C" Hasher* lyraHashCreate(int64_t algorithm) {
    if (algorithm < 0 || static_cast<std::size_t>(algorithm) >= names.size()) return nullptr;
    auto* hash = ::new (lyraGcAllocAtomic(sizeof(Hasher))) Hasher{};
    lyraRuntime::GcNativeRoots roots(hash);
    lyraRuntime::initMutex(hash->mutex);
    hash->algorithm = EVP_MD_fetch(nullptr, names[algorithm], nullptr);
    hash->context = EVP_MD_CTX_new();
    hash->failed = !hash->algorithm || !hash->context || EVP_DigestInit_ex(hash->context, hash->algorithm, nullptr) != 1;
    lyraGcFinalizeUnordered(hash, [](void* object, void*) {
        auto* digest = static_cast<Hasher*>(object);
        EVP_MD_CTX_free(digest->context);
        EVP_MD_free(digest->algorithm);
        uv_mutex_destroy(&digest->mutex);
    });
    return hash;
}

extern "C" int64_t lyraHashUpdate(Hasher* hash, const LyraByteSlice* input) {
    lyraRuntime::BufferLease data(*input, false);
    if (!data) return 1;
    lyraRuntime::Lock lock(hash->mutex);
    if (hash->failed || EVP_DigestUpdate(hash->context, data.data(), input->size) != 1) {
        hash->failed = true;
        return 2;
    }
    return 0;
}

extern "C" int64_t lyraHashReset(Hasher* hash) {
    lyraRuntime::Lock lock(hash->mutex);
    hash->failed = !hash->algorithm || !hash->context || EVP_DigestInit_ex(hash->context, hash->algorithm, nullptr) != 1;
    return hash->failed ? 2 : 0;
}

extern "C" int64_t lyraHashDigestInto(Hasher* hash, const LyraByteSlice* output) {
    lyraRuntime::BufferLease data(*output, true);
    if (!data) return 1;
    unsigned char bytes[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    {
        lyraRuntime::Lock lock(hash->mutex);
        if (hash->failed) return 2;
        auto* copy = EVP_MD_CTX_new();
        if (!copy) return 2;
        const auto ok = EVP_MD_CTX_copy_ex(copy, hash->context) == 1 && EVP_DigestFinal_ex(copy, bytes, &size) == 1;
        EVP_MD_CTX_free(copy);
        if (!ok) return 2;
    }
    if (size > output->size) return 3;
    std::memcpy(data.writableData(), bytes, size);
    return 0;
}
