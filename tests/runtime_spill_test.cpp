#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/task/step.h"
#include "support/timeout.h"
#include "thinking/host.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::canonical;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::SessionStore;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

static std::unique_ptr<Host> makeHost(const std::string &root) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "spill.host_create");
        return nullptr;
    }
    return std::move(*host);
}

static std::string createSession(Host &host, const std::string &cwd) {
    auto created = host.submit(CommandEnvelope{
        1, "createSession",
        objectOf(
            {{"cwd", Json(cwd)}, {"title", Json("Spill Test")}, {"approvalMode", Json("auto")}})});
    if (!created) {
        check(false, "spill.create_session");
        return "";
    }
    return created->find("sessionId")->asString();
}

static std::expected<thinking::kernel::Session, thinking::kernel::Error> openWritableRetry(
    const std::string &root, const std::string &sessionId) {
    SessionStore store(root);
    for (int attempt = 0; attempt < 300; ++attempt) {
        auto session = store.openWritable(sessionId);
        if (session) return session;
        if (session.error().code != "session_busy") {
            return std::unexpected(session.error());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return std::unexpected(thinking::kernel::Error{"session_busy", "retry timeout"});
}

struct ToolRunResult {
    Json body = Json(nullptr);
    Json taskResult = Json(nullptr);
    std::string contentText;
    bool isError = false;
    bool taskDone = false;
    bool taskFailed = false;
};

static ToolRunResult runTool(Host &host, const std::string &root, const std::string &sessionId,
                             const std::string &callId, const std::string &name, const Json &args) {
    ToolRunResult result;
    std::string tid;
    {
        auto session = openWritableRetry(root, sessionId);
        if (!session) {
            check(false, "spill.open_for_task");
            return result;
        }
        const std::uint64_t seq = session->state().seq + 1;
        tid = taskId(seq, 0);
        TaskOp create;
        create.type = "create";
        create.id = tid;
        create.name = "tool";
        create.version = "0.1.0";
        create.phase = "run";
        create.checkpoint =
            objectOf({{"callId", Json(callId)}, {"name", Json(name)}, {"args", args}});
        auto created = session->commit({Op{create}});
        if (!created) {
            check(false, "spill.commit_tool_task");
            return result;
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + thinking::test::scaledTimeout(10000);
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 10);
        if (!events) break;
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (!ro) continue;
        const auto taskIt = ro->state().tasks.find(tid);
        if (taskIt == ro->state().tasks.end()) continue;
        if (taskIt->second.status == "done" || taskIt->second.status == "failed") {
            result.taskDone = taskIt->second.status == "done";
            result.taskFailed = taskIt->second.status == "failed";
            if (taskIt->second.result) result.taskResult = *taskIt->second.result;
            for (const auto &id : ro->state().entryOrder) {
                const auto entryIt = ro->state().entries.find(id);
                if (entryIt == ro->state().entries.end() || entryIt->second.kind != "tool_result") {
                    continue;
                }
                const Json *toolUseId = entryIt->second.body.find("toolUseId");
                if (toolUseId != nullptr && toolUseId->isString() &&
                    toolUseId->asString() == callId) {
                    result.body = entryIt->second.body;
                }
            }
            break;
        }
    }
    if (!result.taskDone && !result.taskFailed) check(false, "spill.tool_wait_timeout");
    if (result.body.isObject()) {
        const Json *isError = result.body.find("isError");
        result.isError = isError != nullptr && isError->isBool() && isError->asBool();
        const Json *content = result.body.find("content");
        if (content != nullptr) {
            result.contentText = content->isString() ? content->asString() : canonical(*content);
        }
    }
    return result;
}

static std::string findSpillId(const std::string &text) {
    const std::string marker = "output spilled to artifact ";
    const std::size_t pos = text.find(marker);
    if (pos == std::string::npos) return "";
    const std::size_t start = pos + marker.size();
    if (start + 16 > text.size()) return "";
    return text.substr(start, 16);
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-spill-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string root = baseStr + "/sessions";
    const std::string work = baseStr + "/work";
    std::filesystem::create_directories(work);
    auto host = makeHost(root);
    if (!host) return 1;
    const std::string sessionId = createSession(*host, work);
    if (sessionId.empty()) return 1;
    SessionStore store(root);
    const std::string sessionDir = store.sessionPath(sessionId);

    // 1) 小输出内联，不产生 artifact。
    auto small = runTool(*host, root, sessionId, "c-small", "Bash",
                         objectOf({{"command", Json("printf spill-inline-ok")}}));
    check(!small.isError && small.contentText.contains("spill-inline-ok") &&
              !small.contentText.contains("spilled to artifact") &&
              !std::filesystem::exists(sessionDir + "/artifacts"),
          "spill.inline_small_untouched");

    // 2) 大输出落盘 + locator + details + spill_read 片段读取。
    auto large = runTool(*host, root, sessionId, "c-large", "Bash",
                         objectOf({{"command", Json("head -c 40000 /dev/zero | tr '\\0' x")}}));
    const std::string spillId = findSpillId(large.contentText);
    check(!large.isError && spillId.size() == 16 &&
              large.contentText.starts_with(std::string(30000, 'x')) &&
              large.contentText.contains("[output spilled to artifact " + spillId +
                                         "; use spill_read(id, offset, limit)]"),
          "spill.large_locator_prefix");
    const std::string artifactPath = sessionDir + "/artifacts/" + spillId + ".txt";
    auto artifact = thinking::kernel::readWholeFile(artifactPath);
    check(artifact.has_value() && artifact->size() > 40000 &&
              artifact->starts_with(std::string(40000, 'x')),
          "spill.large_artifact_full_text");
    if (large.taskResult.isObject()) {
        const Json *details = large.taskResult.find("details");
        const Json *spillIdField =
            details != nullptr && details->isObject() ? details->find("spillId") : nullptr;
        check(spillIdField != nullptr && spillIdField->isString() &&
                  spillIdField->asString() == spillId,
              "spill.large_details_id");
    }
    auto readAll = runTool(*host, root, sessionId, "c-read-all", "spill_read",
                           objectOf({{"id", Json(spillId)}}));
    check(!readAll.isError && artifact && readAll.contentText == *artifact,
          "spill.spill_read_full");
    auto readLine =
        runTool(*host, root, sessionId, "c-read-line", "spill_read",
                objectOf({{"id", Json(spillId)}, {"offset", Json(1)}, {"limit", Json(1)}}));
    check(!readLine.isError && readLine.contentText == "[exit code: 0]",
          "spill.spill_read_offset_limit");
    auto readBad = runTool(*host, root, sessionId, "c-read-bad", "spill_read",
                           objectOf({{"id", Json("../escape")}}));
    check(readBad.isError && readBad.contentText.contains("invalid artifact id"),
          "spill.spill_read_invalid_id");
    auto readMissing = runTool(*host, root, sessionId, "c-read-missing", "spill_read",
                               objectOf({{"id", Json("0000000000000000")}}));
    check(readMissing.isError && readMissing.contentText.contains("spill_read failed"),
          "spill.spill_read_missing_artifact");

    // 3) 落盘失败回退：artifacts 路径被普通文件阻塞。
    const std::string failSession = createSession(*host, work);
    if (!failSession.empty()) {
        const std::string failDir = store.sessionPath(failSession);
        check(thinking::kernel::writeAtomicFile(failDir + "/artifacts", "not-a-directory")
                  .has_value(),
              "spill.setup_block_artifacts");
        auto failedSpill =
            runTool(*host, root, failSession, "c-large-fail", "Bash",
                    objectOf({{"command", Json("head -c 40000 /dev/zero | tr '\\0' y")}}));
        check(!failedSpill.isError &&
                  failedSpill.contentText.starts_with(std::string(40000, 'y')) &&
                  !failedSpill.contentText.contains("spilled to artifact"),
              "spill.failure_keeps_inline");
        bool spillFailedFlag = false;
        if (failedSpill.taskResult.isObject()) {
            const Json *details = failedSpill.taskResult.find("details");
            const Json *flag =
                details != nullptr && details->isObject() ? details->find("spillFailed") : nullptr;
            spillFailedFlag = flag != nullptr && flag->isBool() && flag->asBool();
        }
        check(spillFailedFlag, "spill.failure_marks_details");
        bool bodyFlag = false;
        if (failedSpill.body.isObject()) {
            const Json *details = failedSpill.body.find("details");
            const Json *flag =
                details != nullptr && details->isObject() ? details->find("spillFailed") : nullptr;
            bodyFlag = flag != nullptr && flag->isBool() && flag->asBool();
        }
        check(bodyFlag, "spill.failure_marks_entry_details");
    }

    check(host->shutdown().has_value(), "spill.shutdown");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
