#pragma once

#include "managed.h"
#include "strings.h"

#include <cstdint>
#include <new>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <vector>

namespace lyraRuntime::crypto {

enum Status : int64_t { Ok, Invalid, OutputFull, Busy, Authentication, Backend };

inline const unsigned char* bytes(const void* value) {
    return reinterpret_cast<const unsigned char*>(lyraStringBytes(value));
}

inline const EVP_MD* digest(int64_t index) {
    switch (index) {
        case 0: return EVP_sha256();
        case 1: return EVP_sha384();
        case 2: return EVP_sha512();
        default: return nullptr;
    }
}

struct Data {
    Status status;
    const void* value;
};

inline Data* result(Status status, const void* value = nullptr) {
    GcNativeRoots roots(value);
    return ::new (lyraGcAllocTyped<Data, offsetof(Data, value)>()) Data{status, value};
}

class Scratch {
public:
    explicit Scratch(std::size_t size) : bytes(size) {}
    ~Scratch() { if (!bytes.empty()) OPENSSL_cleanse(bytes.data(), bytes.size()); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;

    unsigned char* data() { return bytes.data(); }
    std::size_t size() const { return bytes.size(); }

private:
    std::vector<unsigned char> bytes;
};

}
