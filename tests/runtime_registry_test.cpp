#include <cstdio>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/signal/sha256.h"
#include "runtime/js/registry.h"
#include "thinking/host.h"
#include "thinking/session.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::arrayOf;
using thinking::kernel::canonical;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::sha256Hex;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static const char *kSmallBundle = R"JS(
var __thinkingExtension = { default: {
  name: "small",
  version: "1.0.0",
  tasks: [{ name: "small_echo", version: "1.0.0", phases: { run: function () { return { kind: "done" }; } } }],
  tools: [{ name: "SmallTool", description: "Small tool.", parameters: { type: "object" }, replay: { class: "pure" }, requires: [], readOnly: true }],
  sections: [{ name: "small_section", order: 5 }],
  wraps: [{ target: "generation", hook: "beforeRequest" }],
  signals: [{ name: "small_signal", version: 1 }],
  commands: [{ name: "small_cmd", run: function () { return { result: { ok: true } }; } }]
} };
)JS";

static const char *kLargeBundle = R"JS(
defineExtension({
  name: "large",
  version: "2.0.0",
  tasks: [
    { name: "large_one", version: "1.0.0", phases: { prepare: function () {}, request: function () {} } },
    { name: "large_two", version: "1.2.3", phases: { run: function () {} } }
  ],
  tools: [
    { name: "LargeRead", description: "Read tool.", parameters: { type: "object" }, replay: { class: "idempotent" }, requires: ["fs.read"] },
    { name: "LargeWrite", description: "Write tool.", parameters: { type: "object" }, replay: { class: "atMostOnce", onUncertain: "ask" }, requires: ["fs.write"], requiresApproval: true }
  ],
  sections: [{ name: "large_a", order: 10 }, { name: "large_b", order: 20 }],
  wraps: [{ target: "tool", hook: "beforeTool" }, { target: "tool", hook: "afterTool" }],
  signals: [{ name: "large_signal", version: 2, schema: { type: "object" } }],
  commands: [{ name: "large_cmd", run: function () {} }],
  descriptions: { note: "large toy extension" }
});
)JS";

static const char *kSmallV2Bundle = R"JS(
var __thinkingExtension = { default: {
  name: "small",
  version: "1.0.0",
  tasks: [{ name: "small_echo", version: "1.0.0", phases: { run: function () { return { kind: "done" }; } } }],
  tools: [{ name: "SmallToolV2", description: "Small tool v2.", parameters: { type: "object" }, replay: { class: "pure" }, requires: [], readOnly: true }],
  commands: [{ name: "small_cmd_v2", run: function () {} }]
} };
)JS";

static Json manifestEntry(const std::string &name, const std::string &version,
                          const std::string &sha, const std::string &file) {
    return objectOf({{"name", Json(name)},
                     {"version", Json(version)},
                     {"sha256", Json(sha)},
                     {"file", Json(file)}});
}

static std::string writeBundle(const std::filesystem::path &dir, const std::string &fileName,
                               const std::string &source) {
    auto written = thinking::kernel::writeAtomicFile((dir / fileName).string(), source);
    check(written.has_value(), ("registry.setup.write." + fileName).c_str());
    return sha256Hex(source);
}

static Json singleArray(Json item) {
    Json::Array array;
    array.push_back(std::move(item));
    return Json(std::move(array));
}

static void writeManifest(const std::filesystem::path &distDir, const Json::Array &entries) {
    std::filesystem::create_directories(distDir);
    check(std::filesystem::is_directory(distDir), "registry.setup.dist_dir");
    auto written = thinking::kernel::writeAtomicFile((distDir / "manifest.json").string(),
                                                     canonical(Json(entries)));
    check(written.has_value(), "registry.setup.manifest");
}

int main() {
    const auto root = std::filesystem::temp_directory_path() / "thinking-registry-test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const auto dist = root / "dist";
    std::filesystem::create_directories(dist);
    const std::string smallSha = writeBundle(dist, "small-1.0.0.js", kSmallBundle);
    const std::string largeSha = writeBundle(dist, "large-2.0.0.js", kLargeBundle);
    const std::string smallV2Sha = writeBundle(dist, "small-1.0.0-v2.js", kSmallV2Bundle);
    const std::string manifestPath = (dist / "manifest.json").string();
    const Json::Array initialManifest = {
        manifestEntry("small", "1.0.0", smallSha, "small-1.0.0.js"),
        manifestEntry("large", "2.0.0", largeSha, "large-2.0.0.js"),
    };
    writeManifest(dist, initialManifest);

    thinking::runtime::RegistryLoadOptions loadOptions;
    loadOptions.builtinsBundlePath = manifestPath;
    auto loaded = thinking::runtime::loadRegistry(loadOptions);
    check(loaded.has_value(), "registry.load_small_and_large");
    if (!loaded) {
        std::printf("registry load error: %s: %s\n", loaded.error().code.c_str(),
                    loaded.error().message.c_str());
        std::filesystem::remove_all(root);
        return 1;
    }
    const auto &registry = *loaded;
    check(registry.extensions().size() == 2, "registry.two_extensions");
    const auto *small = registry.find("small");
    const auto *large = registry.find("large");
    check(small != nullptr && small->version == "1.0.0" && small->sha256 == smallSha,
          "registry.small_meta_and_hash");
    check(large != nullptr && large->version == "2.0.0" && large->definition.tools.size() == 2 &&
              large->definition.descriptions.isObject(),
          "registry.large_meta");
    const auto *smallTask = registry.findTask("small_echo", "1.0.0");
    check(smallTask != nullptr && smallTask->phases.size() == 1 && smallTask->phases[0] == "run",
          "registry.small_task_lookup");
    const auto *smallTool = registry.findTool("SmallTool");
    check(smallTool != nullptr && smallTool->readOnly && smallTool->replayClass == "pure" &&
              smallTool->requirements.empty(),
          "registry.small_tool_lookup");
    const auto *largeWrite = registry.findTool("LargeWrite");
    check(largeWrite != nullptr && largeWrite->replayClass == "atMostOnce" &&
              largeWrite->onUncertain == "ask" && largeWrite->requirements.size() == 1 &&
              largeWrite->requirements[0] == "fs.write" && largeWrite->requiresApproval,
          "registry.large_tool_lookup");
    check(registry.findSection("small_section") != nullptr &&
              registry.findSection("large_b") != nullptr,
          "registry.sections_lookup");
    check(registry.wrapsFor("generation", "beforeRequest").size() == 1 &&
              registry.wrapsFor("tool", "beforeTool").size() == 1 &&
              registry.wrapsFor("tool", "afterTool").size() == 1,
          "registry.wraps_lookup");
    check(registry.findCommand("small_cmd") != nullptr &&
              registry.findCommand("large_cmd") != nullptr,
          "registry.commands_lookup");
    const Json snapshot = registry.snapshot();
    std::string expectedHash;
    if (snapshot.isArray() && snapshot.asArray().size() == 2) {
        expectedHash = sha256Hex(canonical(snapshot));
        const Json *firstHash = snapshot.asArray()[0].find("hash");
        const Json *secondHash = snapshot.asArray()[1].find("hash");
        check(firstHash != nullptr && firstHash->isString() && secondHash != nullptr &&
                  secondHash->isString() && firstHash->asString() == smallSha &&
                  secondHash->asString() == largeSha,
              "registry.snapshot_hashes");
    }
    check(expectedHash.size() == 64 && registry.hash() == expectedHash,
          "registry.hash_matches_snapshot");

    // manifest hash mismatch fails closed.
    writeManifest(dist, {manifestEntry("small", "1.0.0", std::string(64, '0'), "small-1.0.0.js")});
    auto badManifest = thinking::runtime::loadRegistry(loadOptions);
    check(!badManifest && badManifest.error().code == "bundle_load_error",
          "registry.manifest_hash_mismatch");
    writeManifest(dist, initialManifest);

    // Missing definitions and version mismatch.
    auto missing = registry.resolveExtensions(singleArray(objectOf({{"name", Json("absent")}})));
    check(!missing && missing.error().code == "extension_missing", "registry.missing_extension");
    auto mismatch = registry.resolveExtensions(
        singleArray(objectOf({{"name", Json("small")}, {"version", Json("9.9.9")}})));
    check(!mismatch && mismatch.error().code == "definition_version_mismatch",
          "registry.version_mismatch");
    auto resolved = registry.resolveExtensions(singleArray(objectOf({{"name", Json("small")}})));
    check(resolved && resolved->isArray() && resolved->asArray().size() == 1 &&
              resolved->asArray()[0].find("version")->asString() == "1.0.0",
          "registry.resolve_extensions");

    // Duplicate definition across extensions.
    const std::string cloneSource = R"JS(
defineExtension({
  name: "clone",
  version: "1.0.0",
  tasks: [{ name: "small_echo", version: "1.0.0", phases: { run: function () {} } }]
});
)JS";
    const std::string cloneSha = writeBundle(dist, "clone-1.0.0.js", cloneSource);
    writeManifest(dist, {manifestEntry("small", "1.0.0", smallSha, "small-1.0.0.js"),
                         manifestEntry("clone", "1.0.0", cloneSha, "clone-1.0.0.js")});
    auto duplicate = thinking::runtime::loadRegistry(loadOptions);
    check(!duplicate && duplicate.error().code == "duplicate_extension_def",
          "registry.duplicate_task_rejected");
    writeManifest(dist, {manifestEntry("small", "1.0.0", smallSha, "small-1.0.0.js"),
                         manifestEntry("small", "1.0.0", smallV2Sha, "small-1.0.0-v2.js")});
    auto duplicateName = thinking::runtime::loadRegistry(loadOptions);
    check(!duplicateName && duplicateName.error().code == "duplicate_extension_def",
          "registry.duplicate_extension_rejected");
    writeManifest(dist, initialManifest);

    // Host applyRegistry + hot replace + session agent.extensions resolution.
    const std::string sessionsRoot = (root / "sessions").string();
    HostOptions hostOptions;
    hostOptions.sessionsRoot = sessionsRoot;
    hostOptions.builtinsBundlePath = manifestPath;
    auto hostResult = Host::create(hostOptions);
    check(hostResult.has_value(), "registry.host_create");
    if (hostResult) {
        Host &host = **hostResult;
        auto applied = host.submit(CommandEnvelope{
            1, "applyRegistry", objectOf({{"builtinsBundlePath", Json(manifestPath)}})});
        check(applied.has_value() && applied->find("registryHash") != nullptr &&
                  applied->find("registryHash")->asString() == expectedHash,
              "registry.apply_registry_initial");
        const std::string hash1 =
            applied ? applied->find("registryHash")->asString() : std::string();

        const Json::Array v2Manifest = {
            manifestEntry("small", "1.0.0", smallV2Sha, "small-1.0.0-v2.js"),
            manifestEntry("large", "2.0.0", largeSha, "large-2.0.0.js"),
        };
        writeManifest(dist, v2Manifest);
        thinking::runtime::RegistryLoadOptions v2Options;
        v2Options.builtinsBundlePath = manifestPath;
        auto v2Registry = thinking::runtime::loadRegistry(v2Options);
        check(v2Registry && v2Registry->findTool("SmallToolV2") != nullptr &&
                  v2Registry->findCommand("small_cmd_v2") != nullptr &&
                  v2Registry->findTool("SmallTool") == nullptr,
              "registry.sha_changed_bundle_reloaded");
        auto appliedV2 = host.submit(CommandEnvelope{
            2, "applyRegistry", objectOf({{"extensionsDir", Json(root.string())}})});
        check(appliedV2.has_value() && appliedV2->find("registryHash")->asString() != hash1 &&
                  v2Registry && appliedV2->find("registryHash")->asString() == v2Registry->hash(),
              "registry.hot_replace_changes_hash");
        const std::string hash2 =
            appliedV2 ? appliedV2->find("registryHash")->asString() : std::string();

        auto badApply = host.submit(CommandEnvelope{
            3, "applyRegistry",
            objectOf({{"builtinsBundlePath", Json((root / "missing.json").string())}})});
        check(!badApply && badApply.error().code == "bundle_load_error",
              "registry.apply_registry_bad_path");
        auto reapplied = host.submit(CommandEnvelope{
            4, "applyRegistry", objectOf({{"builtinsBundlePath", Json(manifestPath)}})});
        check(reapplied.has_value() && reapplied->find("registryHash")->asString() == hash2,
              "registry.failed_apply_keeps_previous");

        auto created = host.submit(CommandEnvelope{
            5, "createSession",
            objectOf({{"cwd", Json(root.string())},
                      {"extensions", singleArray(objectOf({{"name", Json("small")}}))}})});
        check(created.has_value(), "registry.create_session_with_extensions");
        if (created) {
            const std::string sessionId = created->find("sessionId")->asString();
            thinking::SessionStore store(sessionsRoot);
            auto ro = store.openReadOnly(sessionId);
            const Json *agent = nullptr;
            if (ro) {
                const auto docIt = ro->state().docs.find("agent");
                if (docIt != ro->state().docs.end()) {
                    agent = docIt->second.value.find("extensions");
                }
            }
            check(agent != nullptr && agent->isArray() && agent->asArray().size() == 1 &&
                      agent->asArray()[0].find("name")->asString() == "small" &&
                      agent->asArray()[0].find("version")->asString() == "1.0.0",
                  "registry.create_session_agent_extensions");
        }
        auto missingSession = host.submit(CommandEnvelope{
            6, "createSession",
            objectOf({{"cwd", Json(root.string())},
                      {"extensions", singleArray(objectOf({{"name", Json("absent")}}))}})});
        check(!missingSession && missingSession.error().code == "extension_missing",
              "registry.create_session_missing_extension");
        auto versionSession = host.submit(CommandEnvelope{
            7, "createSession",
            objectOf({{"cwd", Json(root.string())},
                      {"extensions", singleArray(objectOf({{"name", Json("small")},
                                                           {"version", Json("0.0.1")}}))}})});
        check(!versionSession && versionSession.error().code == "definition_version_mismatch",
              "registry.create_session_version_mismatch");
        auto shutdown = host.shutdown();
        check(shutdown.has_value(), "registry.host_shutdown");
    }
    std::filesystem::remove_all(root);
    return g_fail == 0 ? 0 : 1;
}
