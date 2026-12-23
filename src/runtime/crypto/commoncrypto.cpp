#include <array>
#include <cstdlib>
#include <string>

#include "runtime/crypto/backend.h"

#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#endif

#include "kernel/signal/sha256.h"

namespace thinking::runtime::crypto {

std::expected<std::string, kernel::Error> sha256Hex(std::string_view data) {
#if defined(__APPLE__)
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest{};
    CC_SHA256(data.data(), static_cast<CC_LONG>(data.size()), digest.data());
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (const unsigned char byte : digest) {
        out.push_back(kHex[(byte >> 4U) & 0x0FU]);
        out.push_back(kHex[byte & 0x0FU]);
    }
    return out;
#else
    return kernel::sha256Hex(data);
#endif
}

std::expected<std::vector<std::uint8_t>, kernel::Error> randomBytes(std::size_t count) {
    if (count > (64U << 20U)) {
        return std::unexpected(kernel::Error{"crypto_error", "randomBytes count too large"});
    }
    std::vector<std::uint8_t> bytes(count);
    if (count == 0) return bytes;
#if defined(__APPLE__)
    arc4random_buf(bytes.data(), bytes.size());
#else
    std::random_device rd;
    for (auto &byte : bytes) byte = static_cast<std::uint8_t>(rd() & 0xFFU);
#endif
    return bytes;
}

}  // namespace thinking::runtime::crypto
