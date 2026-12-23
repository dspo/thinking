#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "kernel/common/hash.h"
#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/state/fold.h"
#include "thinking/export.h"
#include "thinking/host.h"

using thinking::CommandEnvelope;
using thinking::ExportFormat;
using thinking::exportTranscript;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::arrayOf;
using thinking::kernel::DocOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::parseJson;
using thinking::kernel::SessionStore;
using thinking::kernel::stateToJson;
using thinking::kernel::writeAtomicFile;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string fixtureRoot() {
    return (std::filesystem::path(__FILE__).parent_path() / "fixtures" / "sessions").string();
}

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

struct Fingerprint {
    std::map<std::string, std::string> files;
    bool operator==(const Fingerprint &other) const { return files == other.files; }
};

static Fingerprint fingerprintDir(const std::filesystem::path &dir) {
    Fingerprint result;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return result;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        auto content = thinking::kernel::readWholeFile(entry.path().string());
        const std::string bytes = content ? *content : std::string();
        const auto mtime =
            std::filesystem::last_write_time(entry.path()).time_since_epoch().count();
        const auto relative = std::filesystem::relative(entry.path(), dir).generic_string();
        result.files.emplace(relative, thinking::kernel::xxh3_hex(bytes) + ":" +
                                           std::to_string(bytes.size()) + ":" +
                                           std::to_string(static_cast<long long>(mtime)));
    }
    return result;
}

static std::unique_ptr<Host> makeHost(const std::string &root) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "export.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static std::string exportViaHost(Host &host, const std::string &sessionId,
                                 const std::string &format) {
    auto result = host.submit(CommandEnvelope{
        1, "export", objectOf({{"session", Json(sessionId)}, {"format", Json(format)}})});
    if (!result) {
        check(false, "export.host_command_ok");
        return "";
    }
    const Json *content = result->find("content");
    if (content == nullptr || !content->isString()) {
        check(false, "export.host_content_string");
        return "";
    }
    return content->asString();
}

static std::vector<Json> parseJsonl(const std::string &text) {
    std::vector<Json> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);
        const std::string line =
            end == std::string::npos ? text.substr(start) : text.substr(start, end - start);
        if (!line.empty()) {
            auto parsed = parseJson(line);
            if (parsed) lines.push_back(std::move(*parsed));
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return lines;
}

static std::string sessionIdFromHeader(const std::filesystem::path &dir) {
    auto content = thinking::kernel::readWholeFile((dir / "header.json").string());
    if (!content) return "";
    auto parsed = parseJson(*content);
    if (!parsed) return "";
    const Json *id = parsed->find("sessionId");
    return id != nullptr && id->isString() ? id->asString() : "";
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-export-test";
    std::filesystem::remove_all(base);
    const std::string root = base.string() + "/sessions";
    std::filesystem::create_directories(root);

    // 1) 拷贝 v1 fixture 会话：确定性 + I6 只读纯净。
    const std::filesystem::path fixtureDir = std::filesystem::path(fixtureRoot()) / "basic";
    const std::string fixtureSession = sessionIdFromHeader(fixtureDir);
    check(!fixtureSession.empty(), "export.fixture.session_id");
    const std::filesystem::path copied = std::filesystem::path(root) / fixtureSession;
    std::filesystem::copy(fixtureDir, copied, std::filesystem::copy_options::recursive);
    const Fingerprint beforeFixture = fingerprintDir(copied);
    auto host = makeHost(root);
    if (!host) return 1;
    const std::string fixtureMd1 = exportViaHost(*host, fixtureSession, "markdown");
    const std::string fixtureMd2 = exportViaHost(*host, fixtureSession, "markdown");
    const std::string fixtureJsonl1 = exportViaHost(*host, fixtureSession, "jsonl");
    const std::string fixtureJsonl2 = exportViaHost(*host, fixtureSession, "jsonl");
    check(!fixtureMd1.empty() && fixtureMd1 == fixtureMd2, "export.fixture.markdown_deterministic");
    check(fixtureMd1.contains("# Fixture Session") &&
              fixtureMd1.contains("- sessionId: " + fixtureSession) &&
              fixtureMd1.contains("- model: mock/mock-model") &&
              fixtureMd1.contains("- effort: medium"),
          "export.fixture.markdown_meta");
    check(!fixtureJsonl1.empty() && fixtureJsonl1 == fixtureJsonl2,
          "export.fixture.jsonl_deterministic");
    {
        const auto lines = parseJsonl(fixtureJsonl1);
        check(lines.size() >= 3, "export.fixture.jsonl_line_count");
        bool sessionLine = false;
        bool metaDoc = false;
        bool agentDoc = false;
        bool schemaOk = true;
        for (const auto &line : lines) {
            if (!line.isObject()) {
                schemaOk = false;
                continue;
            }
            const Json *v = line.find("v");
            const Json *kind = line.find("kind");
            const Json *seq = line.find("seq");
            if (v == nullptr || !v->isInt() || v->asInt() != 1 || kind == nullptr ||
                !kind->isString() || seq == nullptr || !seq->isInt()) {
                schemaOk = false;
            }
            if (kind != nullptr && kind->isString() && kind->asString() == "session") {
                sessionLine = true;
            }
            if (kind != nullptr && kind->isString() && kind->asString() == "doc") {
                const Json *name = line.find("name");
                if (name != nullptr && name->isString() && name->asString() == "meta")
                    metaDoc = true;
                if (name != nullptr && name->isString() && name->asString() == "agent")
                    agentDoc = true;
            }
        }
        check(schemaOk, "export.fixture.jsonl_schema_v1_kind_seq");
        check(sessionLine && metaDoc && agentDoc, "export.fixture.jsonl_docs_and_session");
    }
    const Fingerprint afterFixture = fingerprintDir(copied);
    check(beforeFixture == afterFixture, "export.fixture.readonly_dir_unchanged");

    // 2) 丰富会话：覆盖全部 entry 类型，Markdown/JSONL 确定性 + I6。
    auto created = host->submit(CommandEnvelope{2, "createSession",
                                                objectOf({{"cwd", Json("/tmp")},
                                                          {"title", Json("Export Rich")},
                                                          {"model", Json("rich-model")},
                                                          {"provider", Json("rich-provider")}})});
    check(created.has_value(), "export.rich.create_session");
    const std::string richId = created ? created->find("sessionId")->asString() : std::string();
    {
        SessionStore store(root);
        auto session = store.openWritable(richId);
        check(session.has_value(), "export.rich.open_writable");
        if (session) {
            std::vector<Op> ops;
            EntryOp user;
            user.kind = "user";
            user.body =
                objectOf({{"message",
                           objectOf({{"role", Json("user")}, {"content", Json("hello export")}})}});
            ops.emplace_back(user);
            EntryOp assistant;
            assistant.kind = "assistant";
            Json::Array assistantContent;
            assistantContent.emplace_back(
                objectOf({{"type", Json("thinking")}, {"thinking", Json("ponder")}}));
            assistantContent.emplace_back(
                objectOf({{"type", Json("text")}, {"text", Json("# Answer\n\n- one")}}));
            assistantContent.emplace_back(
                objectOf({{"type", Json("tool_use")},
                          {"id", Json("call_1")},
                          {"name", Json("Bash")},
                          {"input", objectOf({{"command", Json("ls")}})}}));
            assistant.body =
                objectOf({{"message", objectOf({{"role", Json("assistant")},
                                                {"content", Json(std::move(assistantContent))}})},
                          {"stopReason", Json("tool_use")}});
            ops.emplace_back(assistant);
            EntryOp toolResult;
            toolResult.kind = "tool_result";
            toolResult.body = objectOf({{"toolUseId", Json("call_1")},
                                        {"name", Json("Bash")},
                                        {"content", Json("out\n")},
                                        {"isError", Json(false)}});
            ops.emplace_back(toolResult);
            EntryOp compaction;
            compaction.kind = "compaction";
            compaction.body =
                objectOf({{"summary", Json("short summary")}, {"head", Json("e-3-0")}});
            ops.emplace_back(compaction);
            EntryOp edit;
            edit.kind = "context_edit";
            edit.body = objectOf({{"target", Json("e-3-2")}, {"replacement", Json("redacted")}});
            ops.emplace_back(edit);
            EntryOp custom;
            custom.kind = "custom";
            custom.body = objectOf(
                {{"customType", Json("event:test")}, {"data", objectOf({{"k", Json("v")}})}});
            ops.emplace_back(custom);
            EntryOp usage;
            usage.kind = "usage";
            usage.body = objectOf({{"input", Json(10)},
                                   {"output", Json(5)},
                                   {"cacheRead", Json(3)},
                                   {"cacheWrite", Json(2)}});
            ops.emplace_back(usage);
            EntryOp system;
            system.kind = "system";
            system.body = objectOf({{"sections", Json::array()}, {"text", Json("sys text")}});
            ops.emplace_back(system);
            EntryOp reset;
            reset.kind = "reset";
            reset.body = objectOf({{"reason", Json("test reset")}});
            ops.emplace_back(reset);
            auto committed = session->commit(std::move(ops));
            check(committed.has_value(), "export.rich.commit_entries");
            auto docCommitted =
                session->commit({Op{DocOp{"usage", 1,
                                          objectOf({{"input", Json(10)},
                                                    {"output", Json(5)},
                                                    {"cacheRead", Json(3)},
                                                    {"cacheWrite", Json(2)},
                                                    {"contextTokens", Json(42)}})}}});
            check(docCommitted.has_value(), "export.rich.commit_usage_doc");
        }
    }
    const std::filesystem::path richDir = std::filesystem::path(root) / richId;
    const Fingerprint richBefore = fingerprintDir(richDir);
    const std::string richMd1 = exportViaHost(*host, richId, "markdown");
    const std::string richMd2 = exportViaHost(*host, richId, "markdown");
    const std::string richJsonl1 = exportViaHost(*host, richId, "jsonl");
    const std::string richJsonl2 = exportViaHost(*host, richId, "jsonl");
    check(!richMd1.empty() && richMd1 == richMd2, "export.rich.markdown_deterministic");
    check(richMd1.contains("# Export Rich") && richMd1.contains("- sessionId: " + richId),
          "export.rich.markdown_header");
    check(richMd1.contains("## User") && richMd1.contains("hello export"),
          "export.rich.markdown_user");
    check(richMd1.contains("## Assistant") && richMd1.contains("Thinking") &&
              richMd1.contains("ponder") && richMd1.contains("**Tool call:** `Bash`") &&
              richMd1.contains("\"command\":\"ls\"") && richMd1.contains("# Answer"),
          "export.rich.markdown_assistant_blocks");
    check(richMd1.contains("### Tool result: Bash (call_1)") && richMd1.contains("out"),
          "export.rich.markdown_tool_result");
    check(richMd1.contains("── compressed ──") && richMd1.contains("short summary"),
          "export.rich.markdown_compaction");
    check(richMd1.contains("context edit") && richMd1.contains("redacted"),
          "export.rich.markdown_context_edit");
    check(richMd1.contains("custom: event:test") && richMd1.contains("\"k\":\"v\""),
          "export.rich.markdown_custom");
    check(richMd1.contains("usage: input=10") && richMd1.contains("**Usage:**") &&
              richMd1.contains("contextTokens=42"),
          "export.rich.markdown_usage");
    check(richMd1.contains("sys text") && richMd1.contains("reset: test reset"),
          "export.rich.markdown_system_reset");
    check(!richJsonl1.empty() && richJsonl1 == richJsonl2, "export.rich.jsonl_deterministic");
    {
        const auto lines = parseJsonl(richJsonl1);
        std::set<std::string> entryKinds;
        bool schemaOk = !lines.empty();
        bool hasUsageDoc = false;
        for (const auto &line : lines) {
            if (!line.isObject()) {
                schemaOk = false;
                continue;
            }
            const Json *v = line.find("v");
            const Json *kind = line.find("kind");
            const Json *seq = line.find("seq");
            if (v == nullptr || !v->isInt() || v->asInt() != 1 || kind == nullptr ||
                !kind->isString() || seq == nullptr || !seq->isInt()) {
                schemaOk = false;
            }
            if (kind != nullptr && kind->isString() && kind->asString() == "entry") {
                const Json *entryKind = line.find("entryKind");
                if (entryKind != nullptr && entryKind->isString()) {
                    entryKinds.insert(entryKind->asString());
                }
            }
            if (kind != nullptr && kind->isString() && kind->asString() == "doc") {
                const Json *name = line.find("name");
                if (name != nullptr && name->isString() && name->asString() == "usage") {
                    hasUsageDoc = true;
                }
            }
        }
        const std::set<std::string> expected = {"user",       "assistant",    "tool_result",
                                                "compaction", "context_edit", "custom",
                                                "usage",      "system",       "reset"};
        check(schemaOk, "export.rich.jsonl_schema");
        check(entryKinds == expected, "export.rich.jsonl_covers_all_entry_kinds");
        check(hasUsageDoc, "export.rich.jsonl_usage_doc");
        check(richJsonl1.contains("\"v\":1") && richJsonl1.contains("\"entryKind\":\"compaction\""),
              "export.rich.jsonl_contains_entry_fields");
    }
    const Fingerprint richAfter = fingerprintDir(richDir);
    check(richBefore == richAfter, "export.rich.readonly_dir_unchanged");

    // 3) 错误路径与直接 API。
    {
        auto ro = SessionStore(root).openReadOnly(richId);
        check(ro.has_value(), "export.direct.open_readonly");
        if (ro) {
            auto md = exportTranscript(ro->state(), richId, ExportFormat::Markdown);
            auto jsonl = exportTranscript(ro->state(), richId, ExportFormat::Jsonl);
            check(md.has_value() && jsonl.has_value() && *md == richMd1 && *jsonl == richJsonl1,
                  "export.direct.api_matches_host");
        }
        auto badFormat = host->submit(CommandEnvelope{
            3, "export", objectOf({{"session", Json(richId)}, {"format", Json("pdf")}})});
        check(!badFormat.has_value() && badFormat.error().code == "invalid_args",
              "export.host.invalid_format");
        auto missing = host->submit(CommandEnvelope{
            4, "export",
            objectOf({{"session", Json("missing-session")}, {"format", Json("markdown")}})});
        check(!missing.has_value() && missing.error().code == "not_found",
              "export.host.missing_session");
        auto missingSessionArg = host->submit(CommandEnvelope{5, "export", Json::object()});
        check(!missingSessionArg.has_value() && missingSessionArg.error().code == "invalid_args",
              "export.host.missing_session_arg");
    }
    check(host->shutdown().has_value(), "export.shutdown");
    check(fingerprintDir(copied) == beforeFixture, "export.fixture.readonly_after_shutdown");
    check(fingerprintDir(richDir) == richBefore, "export.rich.readonly_after_shutdown");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
