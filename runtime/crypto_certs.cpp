#include "crypto_keys.h"
#include "locks.h"

#include <climits>
#include <cstring>
#include <ctime>
#include <memory>
#include <openssl/x509v3.h>

using namespace lyraRuntime::crypto;

namespace {

struct Certificate { X509* value; };
struct Store { uv_mutex_t mutex{}; X509_STORE* value; };
struct Chain { uv_mutex_t mutex{}; STACK_OF(X509)* value; };

}

extern "C" Certificate* lyraCryptoCertificateDecode(const void* input) {
    const auto size = lyraStringLength(input);
    if (!size || size > LONG_MAX) return nullptr;
    const auto* cursor = bytes(input);
    const auto* end = cursor + size;
    std::unique_ptr<X509, decltype(&X509_free)> value(d2i_X509(nullptr, &cursor, static_cast<long>(size)), X509_free);
    if (!value || cursor != end) return nullptr;
    auto* handle = ::new (lyraGcAllocAtomic(sizeof(Certificate))) Certificate{value.release()};
    lyraRuntime::GcNativeRoots roots(handle);
    lyraGcFinalizeUnordered(handle, [](void* object, void*) { X509_free(static_cast<Certificate*>(object)->value); });
    return handle;
}

extern "C" Data* lyraCryptoCertificateEncode(const Certificate* certificate) {
    const auto size = i2d_X509(certificate->value, nullptr);
    if (size <= 0) return result(Backend);
    Scratch output(size);
    auto* cursor = output.data();
    if (i2d_X509(certificate->value, &cursor) != size) return result(Backend);
    return result(Ok, lyraStringFromBytes(reinterpret_cast<const char*>(output.data()), output.size()));
}

extern "C" Key* lyraCryptoCertificateKey(const Certificate* certificate) {
    return key(X509_get_pubkey(certificate->value), false);
}

extern "C" Store* lyraCryptoTrustStore() {
    auto* value = X509_STORE_new();
    if (!value) return nullptr;
    auto* handle = ::new (lyraGcAllocAtomic(sizeof(Store))) Store{.value = value};
    lyraRuntime::GcNativeRoots roots(handle);
    lyraRuntime::initMutex(handle->mutex);
    lyraGcFinalizeUnordered(handle, [](void* object, void*) {
        auto* store = static_cast<Store*>(object);
        X509_STORE_free(store->value);
        uv_mutex_destroy(&store->mutex);
    });
    return handle;
}

extern "C" int64_t lyraCryptoTrustStoreAdd(Store* store, const Certificate* certificate) {
    lyraRuntime::Lock lock(store->mutex);
    return X509_STORE_add_cert(store->value, certificate->value) == 1 ? Ok : Backend;
}

extern "C" X509_STORE* lyraCryptoTrustStoreRetain(Store* store) {
    lyraRuntime::Lock lock(store->mutex);
    return X509_STORE_up_ref(store->value) == 1 ? store->value : nullptr;
}

extern "C" Chain* lyraCryptoCertificateChain() {
    auto* value = sk_X509_new_null();
    if (!value) return nullptr;
    auto* handle = ::new (lyraGcAllocAtomic(sizeof(Chain))) Chain{.value = value};
    lyraRuntime::GcNativeRoots roots(handle);
    lyraRuntime::initMutex(handle->mutex);
    lyraGcFinalizeUnordered(handle, [](void* object, void*) {
        auto* chain = static_cast<Chain*>(object);
        sk_X509_pop_free(chain->value, X509_free);
        uv_mutex_destroy(&chain->mutex);
    });
    return handle;
}

extern "C" int64_t lyraCryptoCertificateChainAdd(Chain* chain, const Certificate* certificate) {
    lyraRuntime::Lock lock(chain->mutex);
    if (X509_up_ref(certificate->value) != 1) return Backend;
    if (sk_X509_push(chain->value, certificate->value) > 0) return Ok;
    X509_free(certificate->value);
    return Backend;
}

extern "C" int64_t lyraCryptoCertificateVerify(Store* trust, Chain* chain, const Certificate* certificate,
    int64_t identityKind, const void* identity, uint8_t hasTime, int64_t epoch) {
    const auto* name = lyraStringBytes(identity);
    const auto size = lyraStringLength(identity);
    if (identityKind && (!size || std::memchr(name, '\0', size))) return Invalid;
    lyraRuntime::Lock storeLock(trust->mutex);
    lyraRuntime::Lock chainLock(chain->mutex);
    std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> context(X509_STORE_CTX_new(), X509_STORE_CTX_free);
    if (!context || X509_STORE_CTX_init(context.get(), trust->value, certificate->value, chain->value) != 1) return Backend;
    auto* parameters = X509_STORE_CTX_get0_param(context.get());
    if (hasTime) {
        const auto instant = static_cast<std::time_t>(epoch);
        if (static_cast<int64_t>(instant) != epoch) return Invalid;
        X509_VERIFY_PARAM_set_time(parameters, instant);
    }
    if (identityKind && X509_STORE_CTX_set_purpose(context.get(), X509_PURPOSE_SSL_SERVER) != 1) return Backend;
    if (identityKind == 1) {
        X509_VERIFY_PARAM_set_hostflags(parameters, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
        if (X509_VERIFY_PARAM_set1_host(parameters, name, size) != 1) return Invalid;
    }
    if (identityKind == 2 && X509_VERIFY_PARAM_set1_ip_asc(parameters, name) != 1) return Invalid;
    const auto verified = X509_verify_cert(context.get());
    return verified == 1 ? Ok : verified == 0 ? Authentication : Backend;
}
