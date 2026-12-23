#include <cstdio>
#include <string>

#include "kernel/common/json.h"
#include "runtime/crypto/backend.h"
#include "runtime/effect/crypto_provider.h"

using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::runtime::CryptoProvider;
using thinking::runtime::EffectContext;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string b64decode(const std::string &text) {
    static const std::string kTable =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int value = 0, bits = 0;
    for (char c : text) {
        auto pos = kTable.find(c);
        if (pos == std::string::npos) continue;
        value = (value << 6) | static_cast<int>(pos);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((value >> bits) & 0xFF));
        }
    }
    return out;
}

int main() {
    auto empty = thinking::runtime::crypto::sha256Hex("");
    check(empty.has_value() &&
              *empty == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "crypto.backend.sha256_empty");
    auto abc = thinking::runtime::crypto::sha256Hex("abc");
    check(abc.has_value() &&
              *abc == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "crypto.backend.sha256_abc");
    auto fox = thinking::runtime::crypto::sha256Hex("The quick brown fox jumps over the lazy dog");
    check(fox.has_value() &&
              *fox == "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592",
          "crypto.backend.sha256_fox");
    auto random = thinking::runtime::crypto::randomBytes(16);
    check(random.has_value() && random->size() == 16, "crypto.backend.random_length");
    auto r0 = thinking::runtime::crypto::randomBytes(0);
    check(r0.has_value() && r0->empty(), "crypto.backend.random_zero");
    check(!thinking::runtime::crypto::randomBytes(1ULL << 40U).has_value(),
          "crypto.backend.random_too_large");

    CryptoProvider provider;
    EffectContext ctx;
    auto sha = provider.perform("crypto.sha256", objectOf({{"text", Json("abc")}}), ctx);
    check(sha.has_value() && sha->find("hex")->asString() == *abc, "crypto.provider.sha256");
    auto bytes = provider.perform("crypto.randomBytes", objectOf({{"n", Json(12)}}), ctx);
    check(bytes.has_value() && b64decode(bytes->find("base64")->asString()).size() == 12,
          "crypto.provider.random_bytes");
    auto bytes2 = provider.perform("crypto.randomBytes", objectOf({{"n", Json(12)}}), ctx);
    check(bytes2.has_value() &&
              bytes->find("base64")->asString() != bytes2->find("base64")->asString(),
          "crypto.provider.random_nondeterministic");
    check(!provider.perform("crypto.sha256", Json::object(), ctx).has_value(),
          "crypto.provider.missing_text");
    check(!provider.perform("crypto.randomBytes", objectOf({{"n", Json(-1)}}), ctx).has_value(),
          "crypto.provider.negative_n");
    check(!provider.perform("crypto.unknown", Json::object(), ctx).has_value(),
          "crypto.provider.unknown_kind");
    return g_fail == 0 ? 0 : 1;
}
