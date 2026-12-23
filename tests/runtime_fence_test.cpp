#include <cstdio>
#include <filesystem>
#include <string>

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

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-fence-test";
    std::filesystem::remove_all(base);
    const auto root = base / "root";
    const auto outside = base / "outside";
    std::filesystem::create_directories(root);
    std::filesystem::create_directories(outside);
    const std::string rootStr = std::filesystem::weakly_canonical(root).string();
    const std::string outsideStr = std::filesystem::weakly_canonical(outside).string();

    EffectContext sandbox;
    sandbox.cwd = rootStr;
    sandbox.accessMode = "sandbox";
    sandbox.writableRoots = {rootStr};
    FsProvider provider;

    auto inside = provider.perform(
        "fs.write", objectOf({{"path", Json("inside.txt")}, {"content", Json("ok")}}), sandbox);
    check(inside.has_value() && std::filesystem::exists(rootStr + "/inside.txt"),
          "fence.write_inside_allowed");

    const std::string outsideFile = outsideStr + "/escape.txt";
    auto denied = provider.perform(
        "fs.write", objectOf({{"path", Json(outsideFile)}, {"content", Json("bad")}}), sandbox);
    check(!denied.has_value() && denied.error().code == "fence_denied" &&
              !std::filesystem::exists(outsideFile),
          "fence.write_outside_denied_no_file");

    auto prefixTrap = provider.perform(
        "fs.write", objectOf({{"path", Json(rootStr + "2/x.txt")}, {"content", Json("bad")}}),
        sandbox);
    check(!prefixTrap.has_value() && prefixTrap.error().code == "fence_denied",
          "fence.prefix_boundary_checked");

    auto makeDir =
        provider.perform("fs.createDir", objectOf({{"path", Json(outsideStr + "/new")}}), sandbox);
    check(!makeDir.has_value() && makeDir.error().code == "fence_denied" &&
              !std::filesystem::exists(outsideStr + "/new"),
          "fence.create_dir_outside_denied");

    check(thinking::fs::WriteFile(outsideStr + "/keep.txt", "keep").has_value(),
          "fence.setup.outside");
    auto remove = provider.perform("fs.remove",
                                   objectOf({{"path", Json(outsideStr + "/keep.txt")}}), sandbox);
    check(!remove.has_value() && remove.error().code == "fence_denied" &&
              std::filesystem::exists(outsideStr + "/keep.txt"),
          "fence.remove_outside_denied");

    const std::string link = rootStr + "/link";
    std::filesystem::create_directory_symlink(outsideStr, link);
    auto symlinkWrite = provider.perform(
        "fs.write", objectOf({{"path", Json(link + "/via-link.txt")}, {"content", Json("bad")}}),
        sandbox);
    check(!symlinkWrite.has_value() && symlinkWrite.error().code == "fence_denied" &&
              !std::filesystem::exists(outsideStr + "/via-link.txt"),
          "fence.symlink_escape_denied");
    auto symlinkRead =
        provider.perform("fs.read", objectOf({{"path", Json(link + "/keep.txt")}}), sandbox);
    check(symlinkRead.has_value() && symlinkRead->find("content")->asString() == "keep",
          "fence.read_outside_allowed");

    const std::string editFile = outsideStr + "/edit.txt";
    check(thinking::fs::WriteFile(editFile, "a\nb\n").has_value(), "fence.setup.edit");
    const std::string patch =
        "[" + editFile + "#" + thinking::edit::Tag("a\nb\n") + "]\nPUT 1.=1:\n+X\n";
    auto editDenied = provider.perform("fs.edit", objectOf({{"patch", Json(patch)}}), sandbox);
    check(!editDenied.has_value() && editDenied.error().code == "fence_denied",
          "fence.edit_outside_denied");
    auto editContent = thinking::fs::ReadFile(editFile);
    check(editContent.has_value() && *editContent == "a\nb", "fence.edit_outside_unchanged");

    EffectContext full = sandbox;
    full.accessMode = "full";
    full.writableRoots.clear();
    auto fullWrite = provider.perform(
        "fs.write", objectOf({{"path", Json(outsideStr + "/full.txt")}, {"content", Json("ok")}}),
        full);
    check(fullWrite.has_value() && std::filesystem::exists(outsideStr + "/full.txt"),
          "fence.full_mode_no_fence");

    auto editInside = provider.perform(
        "fs.write", objectOf({{"path", Json("edit-in.txt")}, {"content", Json("a\nb\n")}}),
        sandbox);
    check(editInside.has_value(), "fence.setup.edit_inside");
    const std::string insideEdit = rootStr + "/edit-in.txt";
    const std::string insidePatch =
        "[" + insideEdit + "#" + thinking::edit::Tag("a\nb\n") + "]\nPUT 1.=1:\n+X\n";
    auto editOk = provider.perform("fs.edit", objectOf({{"patch", Json(insidePatch)}}), sandbox);
    check(editOk.has_value(), "fence.edit_inside_allowed");

    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
