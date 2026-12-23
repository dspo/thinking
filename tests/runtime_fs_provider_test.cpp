#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "kernel/common/json.h"
#include "runtime/effect/fs_provider.h"
#include "runtime/textfile/fs_ops.h"
#include "runtime/textfile/hashline.h"

using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::runtime::EffectContext;
using thinking::runtime::FsProvider;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string tempDir(const std::string &tag) {
    const auto dir = std::filesystem::temp_directory_path() / ("thinking-fs-test-" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return std::filesystem::weakly_canonical(dir).string();
}

static std::string base64Decode(const std::string &text) {
    static const std::string kTable =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int value = 0;
    int bits = 0;
    for (const char c : text) {
        const auto pos = kTable.find(c);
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

static Json pathArg(const std::string &path) { return objectOf({{"path", Json(path)}}); }

static void testFsBasics() {
    const std::string dir = tempDir("basic");
    EffectContext ctx;
    ctx.cwd = dir;
    ctx.accessMode = "full";
    FsProvider provider;

    auto write = provider.perform(
        "fs.write",
        objectOf({{"path", Json("sub/a.txt")}, {"content", Json("line1\nline2\nline3")}}), ctx);
    check(write.has_value() && write->find("bytes")->asInt() == 17, "fs.write.relative_nested");
    check(std::filesystem::exists(dir + "/sub/a.txt"), "fs.write.created_file");

    auto read = provider.perform("fs.read", pathArg("sub/a.txt"), ctx);
    check(read.has_value() && read->find("content")->asString() == "line1\nline2\nline3",
          "fs.read.full");
    auto slice = provider.perform(
        "fs.read", objectOf({{"path", Json("sub/a.txt")}, {"offset", Json(1)}, {"limit", Json(1)}}),
        ctx);
    check(slice.has_value() && slice->find("content")->asString() == "line2",
          "fs.read.offset_limit");
    auto missing = provider.perform("fs.read", pathArg("missing.txt"), ctx);
    check(!missing.has_value() && missing.error().code == "fs_error", "fs.read.missing_error");
    auto missingArg = provider.perform("fs.read", Json::object(), ctx);
    check(!missingArg.has_value() && !missingArg.error().message.empty(), "fs.read.missing_arg");

    auto exists = provider.perform("fs.exists", pathArg("sub/a.txt"), ctx);
    check(exists.has_value() && exists->find("exists")->asBool(), "fs.exists.true");
    auto notExists = provider.perform("fs.exists", pathArg("none"), ctx);
    check(notExists.has_value() && !notExists->find("exists")->asBool(), "fs.exists.false");

    auto info = provider.perform("fs.fileInfo", pathArg("sub/a.txt"), ctx);
    check(info.has_value() && info->find("isFile")->asBool() && !info->find("isDir")->asBool() &&
              info->find("size")->asInt() == 17,
          "fs.file_info");

    const std::string binary = std::string("\x00\x01\x02hello", 8);
    check(thinking::fs::WriteFile(dir + "/data.bin", binary).has_value(), "fs.setup.binary");
    auto bytes = provider.perform("fs.readBytes", pathArg("data.bin"), ctx);
    check(bytes.has_value() && base64Decode(bytes->find("dataBase64")->asString()) == binary &&
              bytes->find("mimeType")->asString() == "application/octet-stream",
          "fs.read_bytes.base64");
    auto tooSmall = provider.perform(
        "fs.readBytes", objectOf({{"path", Json("data.bin")}, {"maxBytes", Json(2)}}), ctx);
    check(!tooSmall.has_value() && tooSmall.error().code == "fs_error",
          "fs.read_bytes.max_bytes_error");

    auto list = provider.perform("fs.listDir", pathArg("sub"), ctx);
    check(list.has_value() && list->find("entries")->asArray().size() == 1 &&
              list->find("entries")->asArray()[0].find("name")->asString() == "a.txt",
          "fs.list_dir.sorted_entries");

    auto makeDir = provider.perform("fs.createDir", pathArg("new/nested"), ctx);
    check(makeDir.has_value() && makeDir->find("created")->asBool(), "fs.create_dir.created");
    auto makeDirAgain = provider.perform("fs.createDir", pathArg("new/nested"), ctx);
    check(makeDirAgain.has_value() && !makeDirAgain->find("created")->asBool(),
          "fs.create_dir.existing_false");

    auto remove = provider.perform("fs.remove", pathArg("new"), ctx);
    check(remove.has_value() && !std::filesystem::exists(dir + "/new"), "fs.remove.recursive");
    auto removeMissing = provider.perform("fs.remove", pathArg("no-such-file"), ctx);
    check(removeMissing.has_value(), "fs.remove.missing_noop");

    auto absolute = provider.perform("fs.absolutePath", pathArg("sub/a.txt"), ctx);
    check(absolute.has_value() && absolute->find("abs")->asString() == dir + "/sub/a.txt",
          "fs.absolute_path.relative_cwd");
    auto tilde = provider.perform("fs.absolutePath", pathArg("~"), ctx);
    const char *home = std::getenv("HOME");
    check(tilde.has_value() && tilde->find("abs")->isString() &&
              (home == nullptr || tilde->find("abs")->asString().starts_with(home)),
          "fs.absolute_path.tilde_expansion");
}

static void testFsEdit() {
    const std::string dir = tempDir("edit");
    EffectContext ctx;
    ctx.cwd = dir;
    FsProvider provider;
    const std::string target = dir + "/edit.txt";
    check(thinking::fs::WriteFile(target, "alpha\nbeta\ngamma\n").has_value(), "fs.edit.setup");
    const std::string tag = thinking::edit::Tag("alpha\nbeta\ngamma\n");
    const std::string patch = "[" + target + "#" + tag + "]\nPUT 2.=2:\n+BETA\n";
    auto edited = provider.perform("fs.edit", objectOf({{"patch", Json(patch)}}), ctx);
    check(edited.has_value(), "fs.edit.applied");
    if (edited) {
        check(edited->find("files")->asArray().size() == 1 &&
                  edited->find("files")->asArray()[0].find("changed")->asBool() &&
                  edited->find("files")->asArray()[0].find("tag")->asString() != tag,
              "fs.edit.result_shape");
    }
    auto content = thinking::fs::ReadFile(target);
    check(content.has_value() && *content == "alpha\nBETA\ngamma", "fs.edit.file_content");
    auto badPatch = provider.perform("fs.edit", objectOf({{"patch", Json("not a patch")}}), ctx);
    check(!badPatch.has_value() && badPatch.error().code == "fs_error", "fs.edit.invalid_patch");
}

int main() {
    testFsBasics();
    testFsEdit();
    return g_fail == 0 ? 0 : 1;
}
