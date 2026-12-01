#pragma once

#include "crypto.h"

namespace lyraRuntime::crypto {

enum class KeyKind : int64_t { Ed25519, X25519, Rsa, EcdsaP256, EcdsaP384, EcdsaP521, Unsupported };

struct Key {
    EVP_PKEY* value;
    KeyKind kind;
};

Key* key(EVP_PKEY* owned, bool privateKey);

}
