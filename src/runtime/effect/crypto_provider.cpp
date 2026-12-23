#include "runtime/effect/crypto_provider.h"

#include <array>
#include <string>
#include <vector>

#include "runtime/crypto/backend.h"

namespace thinking::runtime {

namespace {
std::string base64Encode(const std::vector<std::uint8_t> &bytes) {
    static constexpr std::array<char, 64> kTable = {
        'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P',
        'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', 'a', 'b', 'c', 'd', 'e', 'f',
        'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v',
        'w', 'x', 'y', 'z', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '+', '/'};
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t b0 = bytes[i];
        const std::uint32_t b1 = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        const std::uint32_t b2 = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const std::uint32_t triple = (b0 << 16U) | (b1 << 8U) | b2;
        out.push_back(kTable[(triple >> 18U) & 0x3FU]);
        out.push_back(kTable[(triple >> 12U) & 0x3FU]);
        out.push_back(i + 1 < bytes.size() ? kTable[(triple >> 6U) & 0x3FU] : '=');
        out.push_back(i + 2 < bytes.size() ? kTable[triple & 0x3FU] : '=');
    }
    return out;
}
}  // namespace

std::expected<kernel::Json, kernel::Error> CryptoProvider::perform(const std::string &kind,
                                                                   const kernel::Json &args,
                                                                   const EffectContext &ctx) const {
    (void)ctx;
    if (kind == "crypto.sha256") {
        const kernel::Json *text = args.find("text");
        if (!text || !text->isString()) {
            return std::unexpected(kernel::Error{"crypto_error", "text required"});
        }
        auto hex = crypto::sha256Hex(text->asString());
        if (!hex) return std::unexpected(hex.error());
        return kernel::objectOf({{"hex", kernel::Json(*hex)}});
    }
    if (kind == "crypto.randomBytes") {
        const kernel::Json *n = args.find("n");
        if (!n || !n->isInt() || n->asInt() < 0) {
            return std::unexpected(kernel::Error{"crypto_error", "n must be non-negative int"});
        }
        auto bytes = crypto::randomBytes(static_cast<std::size_t>(n->asInt()));
        if (!bytes) return std::unexpected(bytes.error());
        return kernel::objectOf({{"base64", kernel::Json(base64Encode(*bytes))}});
    }
    return std::unexpected(kernel::Error{"unsupported_effect", "unknown crypto kind " + kind});
}

}  // namespace thinking::runtime
