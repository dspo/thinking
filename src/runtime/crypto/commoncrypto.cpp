#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "runtime/crypto/backend.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#elif defined(_WIN32)
#include <bcrypt.h>
#endif

#include "kernel/signal/sha256.h"

namespace thinking::runtime::crypto {

#if defined(__APPLE__) || defined(_WIN32)
namespace {

std::string toHex(const std::uint8_t *bytes, std::size_t count) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(count * 2U);
    for (std::size_t i = 0; i < count; ++i) {
        out.push_back(kHex[(bytes[i] >> 4U) & 0x0FU]);
        out.push_back(kHex[bytes[i] & 0x0FU]);
    }
    return out;
}

}  // namespace
#endif

std::expected<std::string, kernel::Error> sha256Hex(std::string_view data) {
#if defined(__APPLE__)
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest{};
    CC_SHA256(data.data(), static_cast<CC_LONG>(data.size()), digest.data());
    return toHex(digest.data(), digest.size());
#elif defined(_WIN32)
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    auto cleanup = [&]() {
        if (hash != nullptr) BCryptDestroyHash(hash);
        if (alg != nullptr) BCryptCloseAlgorithmProvider(alg, 0);
    };
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        return std::unexpected(kernel::Error{"crypto_error", "CNG open sha256 failed"});
    }
    DWORD objectLength = 0;
    DWORD resultBytes = 0;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                          static_cast<PUCHAR>(static_cast<void *>(&objectLength)),
                          sizeof(objectLength), &resultBytes, 0) < 0) {
        cleanup();
        return std::unexpected(kernel::Error{"crypto_error", "CNG hash property failed"});
    }
    std::vector<unsigned char> object(objectLength);
    if (BCryptCreateHash(alg, &hash, object.data(), objectLength, nullptr, 0, 0) < 0) {
        cleanup();
        return std::unexpected(kernel::Error{"crypto_error", "CNG create hash failed"});
    }
    const auto *input = static_cast<const unsigned char *>(static_cast<const void *>(data.data()));
    if (!data.empty() &&
        BCryptHashData(hash, const_cast<PUCHAR>(input), static_cast<ULONG>(data.size()), 0) < 0) {
        cleanup();
        return std::unexpected(kernel::Error{"crypto_error", "CNG hash data failed"});
    }
    std::array<unsigned char, 32> digest{};
    if (BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) {
        cleanup();
        return std::unexpected(kernel::Error{"crypto_error", "CNG finish hash failed"});
    }
    cleanup();
    return toHex(digest.data(), digest.size());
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
#elif defined(_WIN32)
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        return std::unexpected(kernel::Error{"crypto_error", "CNG random failed"});
    }
#else
    std::random_device rd;
    for (auto &byte : bytes) byte = static_cast<std::uint8_t>(rd() & 0xFFU);
#endif
    return bytes;
}

}  // namespace thinking::runtime::crypto
