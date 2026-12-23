#include <cstdio>
#include <filesystem>
#include <string>

#include "kernel/common/hash.h"
#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"

using thinking::kernel::arrayOf;
using thinking::kernel::canonical;
using thinking::kernel::effectKey;
using thinking::kernel::entryId;
using thinking::kernel::Error;
using thinking::kernel::hex64;
using thinking::kernel::isValidDocName;
using thinking::kernel::isValidExtensionName;
using thinking::kernel::isValidSemver;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::parseJson;
using thinking::kernel::recipeId;
using thinking::kernel::taskId;
using thinking::kernel::uuidv7;
using thinking::kernel::xxh3_64;
using thinking::kernel::xxh3_hex;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static void testCanonical() {
    check(canonical(Json()) == "null", "common.canonical.null");
    check(canonical(Json(true)) == "true", "common.canonical.bool");
    check(canonical(Json(-42)) == "-42", "common.canonical.int");
    check(canonical(Json::object()) == "{}", "common.canonical.empty_object");
    check(canonical(Json::array()) == "[]", "common.canonical.empty_array");

    Json nested = objectOf({{"b", Json(1)},
                            {"a", arrayOf({Json(1), Json("x"), Json(), Json(false)})},
                            {"c", objectOf({{"z", Json("q")}, {"m", Json(2)}})}});
    check(canonical(nested) == R"({"a":[1,"x",null,false],"b":1,"c":{"m":2,"z":"q"}})",
          "common.canonical.sorted_nested");

    const std::string unicode = "\xE4\xB8\xAD\xE6\x96\x87";
    check(canonical(Json(unicode)) == "\"" + unicode + "\"", "common.canonical.utf8_raw");

    std::string ctrl;
    ctrl.push_back('"');
    ctrl.push_back('\n');
    ctrl.push_back('\\');
    ctrl.push_back('\x01');
    ctrl.push_back('"');
    check(canonical(Json(std::string("\"\n\\\x01"))) == R"("\"\u000a\\\u0001")",
          "common.canonical.escapes");

    auto round = parseJson(R"({"a":[1,"x",null,false],"b":1,"c":{"m":2,"z":"q"}})");
    check(round.has_value() && canonical(*round) == canonical(nested), "common.parse.roundtrip");
    auto unicodeRound = parseJson(R"("\u4e2d\u6587")");
    check(unicodeRound.has_value() && unicodeRound->asString() == unicode,
          "common.parse.unicode_escape");
    auto surrogate = parseJson(R"("\ud83d\ude00")");
    check(surrogate.has_value() && surrogate->asString() == "\xF0\x9F\x98\x80",
          "common.parse.surrogate_pair");
    auto ws = parseJson(" \n\t { \"a\" : 1 , \"b\" : [ ] } \r\n");
    check(ws.has_value() && canonical(*ws) == R"({"a":1,"b":[]})", "common.parse.whitespace");
    auto neg = parseJson("-0");
    check(neg.has_value() && canonical(*neg) == "0", "common.parse.negative_zero");
}

static void testRejects() {
    check(!parseJson("1.5").has_value(), "common.parse.reject_float");
    check(!parseJson("1e3").has_value(), "common.parse.reject_exponent");
    check(!parseJson("01").has_value(), "common.parse.reject_leading_zero");
    check(!parseJson("9223372036854775808").has_value(), "common.parse.reject_overflow");
    check(!parseJson("{\"a\":1,\"a\":2}").has_value(), "common.parse.reject_duplicate_key");
    check(!parseJson("\"\\uD800\"").has_value(), "common.parse.reject_lone_surrogate");
    check(!parseJson("\"a\nb\"").has_value(), "common.parse.reject_raw_control");
    check(!parseJson("[1,]").has_value(), "common.parse.reject_trailing_comma");
    check(!parseJson("{}{}").has_value(), "common.parse.reject_trailing_data");
    check(!parseJson("").has_value(), "common.parse.reject_empty");
}

static void testHash() {
    check(hex64(0) == "0000000000000000", "common.hash.hex_padding");
    check(xxh3_64("") == 0x2d06800538d394c2ULL, "common.hash.xxh3_empty_vector");
    check(xxh3_64("abc") == 0x78af5f94892f3950ULL, "common.hash.xxh3_abc_vector");
    check(xxh3_hex("abc") == "78af5f94892f3950", "common.hash.xxh3_abc_hex");
    check(xxh3_hex("abc") == xxh3_hex("abc"), "common.hash.deterministic");
    check(xxh3_64("abd") != xxh3_64("abc"), "common.hash.sensitive");
}

static void testIdsAndVersions() {
    check(entryId(7, 2) == "e-7-2", "common.id.entry");
    check(taskId(3, 0) == "t-3-0", "common.id.task");
    check(recipeId(9, 4) == "r-9-4", "common.id.recipe");
    check(effectKey("t-3-0", "run", 5) == "t-3-0:run:5", "common.id.effect_key");
    check(isValidSemver("1.2.3"), "common.version.semver_ok");
    check(!isValidSemver("1.2"), "common.version.semver_short");
    check(!isValidSemver("1.2.3-beta"), "common.version.semver_suffix_rejected");
    check(!isValidSemver("v1.2.3"), "common.version.semver_prefix_rejected");
    check(isValidExtensionName("coding"), "common.name.ext_ok");
    check(isValidExtensionName("providers-opencode2"), "common.name.ext_digits_ok");
    check(!isValidExtensionName("Coding"), "common.name.ext_upper_rejected");
    check(!isValidExtensionName("a_b"), "common.name.ext_underscore_rejected");
    check(isValidDocName("x.coding.state"), "common.name.doc_ok");
    check(!isValidDocName("1bad"), "common.name.doc_digit_rejected");
    const auto id = uuidv7(1700000000000);
    check(id.size() == 36 && id[14] == '7' &&
              (id[19] == '8' || id[19] == '9' || id[19] == 'a' || id[19] == 'b'),
          "common.id.uuidv7_shape");
}

static void testIo() {
    const auto dir = std::filesystem::temp_directory_path() / "thinking-common-test";
    std::filesystem::remove_all(dir);
    const auto path = dir / "sub" / "file.txt";
    auto write = thinking::kernel::writeAtomicFile(path.string(), "hello\n");
    check(write.has_value(), "common.io.atomic_write");
    auto read = thinking::kernel::readWholeFile(path.string());
    check(read.has_value() && *read == "hello\n", "common.io.read_back");
    auto bytes = thinking::kernel::readWholeFileBytes(path.string());
    check(bytes.has_value() && bytes->size() == 6, "common.io.read_bytes");
    auto write2 = thinking::kernel::writeAtomicFile(path.string(), "second");
    check(write2.has_value() && thinking::kernel::readWholeFile(path.string()).value() == "second",
          "common.io.overwrite");
    std::filesystem::remove_all(dir);
}

int main() {
    testCanonical();
    testRejects();
    testHash();
    testIdsAndVersions();
    testIo();
    return g_fail == 0 ? 0 : 1;
}
