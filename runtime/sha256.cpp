#include "byte_buffer.h"
#include "locks.h"
#include "managed.h"
#include "strings.h"

#include <cstdint>
#include <new>
#include <openssl/evp.h>

namespace {

struct Sha256 {
    uv_mutex_t mutex;
    EVP_MD_CTX* context;
    bool failed;
};

struct Digest {
    const void* bytes;
};

}

extern "C" Sha256* lyraSha256Create() {
    auto* hash = ::new (lyraGcAllocAtomic(sizeof(Sha256))) Sha256{};
    lyraRuntime::GcNativeRoots roots(hash);
    lyraRuntime::initMutex(hash->mutex);
    hash->context = EVP_MD_CTX_new();
    hash->failed = !hash->context || EVP_DigestInit_ex(hash->context, EVP_sha256(), nullptr) != 1;
    lyraGcFinalizeUnordered(hash, [](void* object, void*) {
        auto* hash = static_cast<Sha256*>(object);
        EVP_MD_CTX_free(hash->context);
        uv_mutex_destroy(&hash->mutex);
    });
    return hash;
}

extern "C" int64_t lyraSha256Update(Sha256* hash, const LyraByteSlice* input) {
    lyraRuntime::BufferLease data(*input, false);
    if (!data) return 1;
    lyraRuntime::Lock lock(hash->mutex);
    if (hash->failed || EVP_DigestUpdate(hash->context, data.data(), input->size) != 1) {
        hash->failed = true;
        return 2;
    }
    return 0;
}

extern "C" Digest* lyraSha256Digest(Sha256* hash) {
    lyraRuntime::GcNativeRoots roots(hash);
    auto* digest = ::new (lyraGcAllocTyped<Digest, offsetof(Digest, bytes)>()) Digest{};
    lyraRuntime::GcNativeRoots result(digest);
    unsigned char output[32];
    unsigned int size = 0;
    {
        lyraRuntime::Lock lock(hash->mutex);
        if (hash->failed) return digest;
        auto* copy = EVP_MD_CTX_new();
        if (!copy) return digest;
        const auto ok = EVP_MD_CTX_copy_ex(copy, hash->context) == 1 && EVP_DigestFinal_ex(copy, output, &size) == 1;
        EVP_MD_CTX_free(copy);
        if (!ok || size != sizeof(output)) return digest;
    }
    const auto* bytes = lyraStringFromBytes(reinterpret_cast<const char*>(output), size);
    lyraRuntime::gcWrite(digest);
    digest->bytes = bytes;
    return digest;
}

extern "C" uint8_t lyraSha256Ok(const Digest* hash) { return hash->bytes != nullptr; }
extern "C" const void* lyraSha256Bytes(const Digest* hash) { return hash->bytes; }
