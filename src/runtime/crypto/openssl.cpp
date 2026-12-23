// Non-Apple fallback backend selection lives in commoncrypto.cpp for v0.1;
// this translation unit is reserved for OpenSSL EVP wiring on Linux.
#include "runtime/crypto/backend.h"

#if !defined(__APPLE__) && !defined(_WIN32)
#include <random>

#include "kernel/signal/sha256.h"

namespace thinking::runtime::crypto {
std::expected<std::string, kernel::Error> sha256HexOpenSslFallback(std::string_view data) {
    return kernel::sha256Hex(data);
}
}  // namespace thinking::runtime::crypto
#endif
