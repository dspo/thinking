#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/hash.h"
#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/signal/sha256.h"
#include "kernel/task/step.h"
#include "support/timeout.h"
#include "thinking/host.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::canonical;
using thinking::kernel::EffectOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::SessionStore;
using thinking::kernel::sha256Hex;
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
        check(false, "codemode.host_create");
        return nullptr;
    }
    return std::move(*host);
}

static std::string createSession(Host &host, const std::string &cwd) {
    auto created = host.submit(CommandEnvelope{1, "createSession",
                                               objectOf({{"cwd", Json(cwd)},
                                                         {"title", Json("Codemode Test")},
                                                         {"approvalMode", Json("auto")}})});
    if (!created) {
        check(false, "codemode.create_session");
        return "";
    }
    return created->find("sessionId")->asString();
}

static std::expected<thinking::kernel::Session, thinking::kernel::Error> openWritableRetry(
    const std::string &root, const std::string &sessionId) {
    SessionStore store(root);
    for (int attempt = 0; attempt < 400; ++attempt) {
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
    std::chrono::milliseconds elapsed{0};
};

static std::string createToolTask(const std::string &root, const std::string &sessionId,
                                  const std::string &callId, const std::string &name,
                                  const Json &args, bool startRunning = false) {
    auto session = openWritableRetry(root, sessionId);
    if (!session) {
        check(false, "codemode.open_for_task");
        return "";
    }
    const std::uint64_t createSeq = session->state().seq + 1;
    std::string tid = taskId(createSeq, 0);
    TaskOp create;
    create.type = "create";
    create.id = tid;
    create.name = "tool";
    create.version = "0.1.0";
    create.phase = "run";
    create.checkpoint = objectOf({{"callId", Json(callId)}, {"name", Json(name)}, {"args", args}});
    auto created = session->commit({Op{create}});
    if (!created) {
        check(false, "codemode.commit_tool_task");
        return "";
    }
    if (startRunning) {
        TaskOp start;
        start.type = "start";
        start.id = tid;
        auto started = session->commit({Op{start}});
        if (!started) {
            check(false, "codemode.start_tool_task");
            return "";
        }
    }
    return tid;
}

static Json waitTask(Host &host, const std::string &root, const std::string &sessionId,
                     const std::string &tid, const std::string &callId,
                     std::chrono::milliseconds timeout) {
    ToolRunResult result;
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 10);
        if (!events) break;
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (!ro) continue;
        const auto taskIt = ro->state().tasks.find(tid);
        if (taskIt == ro->state().tasks.end()) continue;
        if (taskIt->second.status != "done" && taskIt->second.status != "failed") continue;
        result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        result.taskDone = taskIt->second.status == "done";
        result.taskFailed = taskIt->second.status == "failed";
        if (taskIt->second.result) result.taskResult = *taskIt->second.result;
        for (const auto &id : ro->state().entryOrder) {
            const auto entryIt = ro->state().entries.find(id);
            if (entryIt == ro->state().entries.end() || entryIt->second.kind != "tool_result") {
                continue;
            }
            const Json *toolUseId = entryIt->second.body.find("toolUseId");
            if (toolUseId != nullptr && toolUseId->isString() && toolUseId->asString() == callId) {
                result.body = entryIt->second.body;
            }
        }
        break;
    }
    if (result.body.isObject()) {
        const Json *isError = result.body.find("isError");
        result.isError = isError != nullptr && isError->isBool() && isError->asBool();
        const Json *content = result.body.find("content");
        if (content != nullptr) {
            result.contentText = content->isString() ? content->asString() : canonical(*content);
        }
    }
    return result.taskDone || result.taskFailed ? Json::object() : Json(nullptr);
}

static ToolRunResult runTool(
    Host &host, const std::string &root, const std::string &sessionId, const std::string &callId,
    const std::string &name, const Json &args,
    std::chrono::milliseconds timeout = thinking::test::scaledTimeout(10000)) {
    (void)waitTask;
    ToolRunResult result;
    const std::string tid = createToolTask(root, sessionId, callId, name, args);
    if (tid.empty()) return result;
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 10);
        if (!events) break;
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (!ro) continue;
        const auto taskIt = ro->state().tasks.find(tid);
        if (taskIt == ro->state().tasks.end()) continue;
        if (taskIt->second.status != "done" && taskIt->second.status != "failed") continue;
        result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        result.taskDone = taskIt->second.status == "done";
        result.taskFailed = taskIt->second.status == "failed";
        if (taskIt->second.result) result.taskResult = *taskIt->second.result;
        for (const auto &id : ro->state().entryOrder) {
            const auto entryIt = ro->state().entries.find(id);
            if (entryIt == ro->state().entries.end() || entryIt->second.kind != "tool_result") {
                continue;
            }
            const Json *toolUseId = entryIt->second.body.find("toolUseId");
            if (toolUseId != nullptr && toolUseId->isString() && toolUseId->asString() == callId) {
                result.body = entryIt->second.body;
            }
        }
        break;
    }
    if (!result.taskDone && !result.taskFailed) check(false, "codemode.tool_wait_timeout");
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

static bool waitTaskRunning(const std::string &root, const std::string &sessionId,
                            const std::string &tid, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto it = ro->state().tasks.find(tid);
            if (it != ro->state().tasks.end() && it->second.status == "running") return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

static bool waitTaskStatus(const std::string &root, const std::string &sessionId,
                           const std::string &tid, const std::string &status,
                           std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto it = ro->state().tasks.find(tid);
            if (it != ro->state().tasks.end() && it->second.status == status) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

static Json docValue(const std::string &root, const std::string &sessionId,
                     const std::string &name) {
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (!ro) return Json(nullptr);
    const auto it = ro->state().docs.find(name);
    return it == ro->state().docs.end() ? Json(nullptr) : it->second.value;
}

static std::string argsDigest(const Json &args) { return sha256Hex(canonical(args)).substr(0, 16); }

static std::string createRunningTaskWithEffects(const std::string &root,
                                                const std::string &sessionId,
                                                const std::string &callId, const Json &args,
                                                std::vector<Op> effectOps) {
    auto session = openWritableRetry(root, sessionId);
    if (!session) {
        check(false, "codemode.open_for_replay_task");
        return "";
    }
    const std::uint64_t createSeq = session->state().seq + 1;
    std::string tid = taskId(createSeq, 0);
    TaskOp create;
    create.type = "create";
    create.id = tid;
    create.name = "tool";
    create.version = "0.1.0";
    create.phase = "run";
    create.checkpoint =
        objectOf({{"callId", Json(callId)}, {"name", Json("codemode")}, {"args", args}});
    auto created = session->commit({Op{create}});
    if (!created) {
        check(false, "codemode.commit_replay_create");
        return "";
    }
    TaskOp start;
    start.type = "start";
    start.id = tid;
    // 预置子 journal 的 key 使用 taskId:run:0#ordinal。
    for (auto &op : effectOps) {
        if (auto *effect = std::get_if<EffectOp>(&op)) {
            if (effect->key.starts_with("<tid>")) {
                effect->key.replace(0, 5, tid);
            }
        }
    }
    std::vector<Op> ops;
    ops.emplace_back(start);
    for (auto &op : effectOps) ops.push_back(std::move(op));
    auto started = session->commit(std::move(ops));
    if (!started) {
        check(false, "codemode.commit_replay_start");
        return "";
    }
    return tid;
}

static EffectOp resultEffect(const std::string &key, const Json &toolResult,
                             const std::string &tool, const std::string &digest) {
    EffectOp op;
    op.phase = "result";
    op.key = key;
    op.ok = true;
    op.hasValue = true;
    op.value =
        objectOf({{"tool", Json(tool)}, {"argsDigest", Json(digest)}, {"result", toolResult}});
    return op;
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-codemode-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string root = baseStr + "/sessions";
    const std::string work = baseStr + "/work";
    std::filesystem::create_directories(work);
    check(thinking::kernel::writeAtomicFile(work + "/data.txt", "hello-codemode\nsecond-body\n")
              .has_value(),
          "codemode.setup.data_file");
    auto host = makeHost(root);
    if (!host) return 1;
    const std::string sessionId = createSession(*host, work);
    if (sessionId.empty()) return 1;
    SessionStore store(root);

    // 1) 正常执行：嵌套 Read、describeTool、console.log、store/load、文本输出与 details.calls。
    const std::string script =
        "const r = await tools.Read({path:'data.txt'});\n"
        "const info = describeTool('Read');\n"
        "console.log('hello-log');\n"
        "const next = (load('counter') ?? 0) + 1;\n"
        "store('counter', next);\n"
        "return 'code:' + r.output.split('\\n')[1] + ':' + info.name + ':' + next;";
    auto normal =
        runTool(*host, root, sessionId, "cm-1", "codemode", objectOf({{"code", Json(script)}}));

    check(
        !normal.isError && normal.taskDone && normal.contentText == "code:1:hello-codemode:Read:1",
        "codemode.normal_output");
    if (normal.taskResult.isObject()) {
        const Json *details = normal.taskResult.find("details");
        const Json *calls =
            details != nullptr && details->isObject() ? details->find("calls") : nullptr;
        const Json *logs =
            details != nullptr && details->isObject() ? details->find("logs") : nullptr;
        check(calls != nullptr && calls->isArray() && calls->asArray().size() == 1 &&
                  calls->asArray()[0].find("name")->asString() == "Read" &&
                  calls->asArray()[0].find("status")->asString() == "ok" &&
                  calls->asArray()[0].find("argsDigest")->asString().size() == 16,
              "codemode.normal_calls_manifest");
        check(logs != nullptr && logs->isArray() && logs->asArray().size() == 1 &&
                  logs->asArray()[0].asString() == "hello-log",
              "codemode.normal_console_log");
    }
    const Json storeDoc = docValue(root, sessionId, "x.codemode.store");
    check(storeDoc.isObject() && storeDoc.find("counter") != nullptr &&
              storeDoc.find("counter")->isInt() && storeDoc.find("counter")->asInt() == 1,
          "codemode.normal_store_doc");
    auto second = runTool(*host, root, sessionId, "cm-2", "codemode",
                          objectOf({{"code", Json("return 'counter=' + load('counter');")}}));
    check(!second.isError && second.contentText == "counter=1", "codemode.store_survives_next_run");

    auto block = runTool(*host, root, sessionId, "cm-3", "codemode",
                         objectOf({{"code", Json("text('hello-block');")}}));
    check(!block.isError && block.contentText.contains("\"text\":\"hello-block\"") &&
              block.contentText.contains("\"type\":\"text\""),
          "codemode.text_block_output");
    auto ns = runTool(
        *host, root, sessionId, "cm-4", "codemode",
        objectOf({{"code", Json("return describeNamespace().length > 0 ? 'yes' : 'no';")}}));
    check(!ns.isError && ns.contentText == "yes", "codemode.describe_namespace");
    auto imageRun = runTool(*host, root, sessionId, "cm-5", "codemode",
                            objectOf({{"code", Json("image('payload');")}}));
    check(!imageRun.isError && imageRun.contentText.contains("\"type\":\"image\"") &&
              imageRun.contentText.contains("\"data\":\"payload\""),
          "codemode.image_block_output");
    auto clockRun = runTool(*host, root, sessionId, "cm-6", "codemode",
                            objectOf({{"code", Json("return String(Date.now());")}}));
    check(!clockRun.isError && clockRun.contentText == "1700000000000",
          "codemode.virtual_clock_date");

    // 2) 超时：挂死脚本在显式短超时后终止。
    auto timeout = runTool(*host, root, sessionId, "cm-timeout", "codemode",
                           objectOf({{"code", Json("while (true) {}")}, {"timeoutMs", Json(120)}}),
                           thinking::test::scaledTimeout(5000));
    check(timeout.isError && timeout.taskDone && timeout.contentText.contains("timeout") &&
              timeout.elapsed < std::chrono::milliseconds(2000),
          "codemode.timeout_hung_script");

    // 3) 取消：挂死脚本 abort 快速响应。
    {
        const std::string cancelSession = createSession(*host, work);
        const std::string tid = createToolTask(root, cancelSession, "cm-cancel", "codemode",
                                               objectOf({{"code", Json("while (true) {}")}}));
        check(waitTaskRunning(root, cancelSession, tid, thinking::test::scaledTimeout(2000)),
              "codemode.cancel_script_running");
        const auto start = std::chrono::steady_clock::now();
        auto aborted =
            host->submit(CommandEnvelope{2, "abort", objectOf({{"session", Json(cancelSession)}})});
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        check(aborted.has_value() && aborted->find("aborted")->asBool() &&
                  elapsed < std::chrono::milliseconds(1000),
              "codemode.cancel_script_quick");
        check(
            waitTaskStatus(root, cancelSession, tid, "failed", thinking::test::scaledTimeout(500)),
            "codemode.cancel_script_task_failed");
        SessionStore checkStore(root);
        auto ro = checkStore.openReadOnly(cancelSession);
        bool taskAborted = false;
        if (ro) {
            const auto it = ro->state().tasks.find(tid);
            taskAborted = it != ro->state().tasks.end() && it->second.errorKind == "aborted";
        }
        check(taskAborted, "codemode.cancel_script_error_kind");
    }

    // 4) 取消嵌套 Bash：进程组取消传播。
    {
        const std::string cancelSession = createSession(*host, work);
        const std::string started = work + "/bash-started.marker";
        const std::string finished = work + "/bash-finished.marker";
        std::filesystem::remove(started);
        std::filesystem::remove(finished);
        const std::string command =
            "printf started > '" + started + "' && sleep 5 && touch '" + finished + "'";
        const std::string code =
            "const r = await tools.Bash({command: " + canonical(Json(command)) +
            "});\n"
            "return r.output;";
        const std::string tid = createToolTask(root, cancelSession, "cm-bash-cancel", "codemode",
                                               objectOf({{"code", Json(code)}}));
        check(waitTaskRunning(root, cancelSession, tid, thinking::test::scaledTimeout(2000)),
              "codemode.cancel_bash_running");
        const auto markerDeadline =
            std::chrono::steady_clock::now() + thinking::test::scaledTimeout(3000);
        while (!std::filesystem::exists(started) &&
               std::chrono::steady_clock::now() < markerDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(std::filesystem::exists(started), "codemode.cancel_bash_started");
        const auto start = std::chrono::steady_clock::now();
        auto aborted =
            host->submit(CommandEnvelope{2, "abort", objectOf({{"session", Json(cancelSession)}})});
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        check(aborted.has_value() && aborted->find("aborted")->asBool() &&
                  elapsed < std::chrono::milliseconds(1000),
              "codemode.cancel_bash_quick");
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        check(!std::filesystem::exists(finished), "codemode.cancel_bash_child_killed");
    }

    // 5) 嵌套调用 replay：第 1 次命中缓存，第 2 次真实执行；同结果。
    {
        const std::string replaySession = createSession(*host, work);
        const std::string code =
            "const a = await tools.Read({path:'missing.txt'});\n"
            "const b = await tools.Read({path:'data.txt'});\n"
            "return 'r:' + a.output + ':' + b.output.split('\\n')[1];";
        const Json args = objectOf({{"code", Json(code)}});
        const Json cachedArgs = objectOf({{"path", Json("missing.txt")}});
        const Json cachedResult =
            objectOf({{"output", Json("REPLAYED")}, {"isError", Json(false)}});
        std::vector<Op> effects;
        effects.emplace_back(
            resultEffect("<tid>:run:0#0", cachedResult, "Read", argsDigest(cachedArgs)));
        const std::string tid = createRunningTaskWithEffects(root, replaySession, "cm-replay", args,
                                                             std::move(effects));
        check(!tid.empty(), "codemode.replay_setup");
        Json final = waitTask(*host, root, replaySession, tid, "cm-replay",
                              thinking::test::scaledTimeout(5000));
        SessionStore checkStore(root);
        auto ro = checkStore.openReadOnly(replaySession);
        std::string content;
        Json taskResult = Json(nullptr);
        if (ro) {
            const auto tIt = ro->state().tasks.find(tid);
            if (tIt != ro->state().tasks.end() && tIt->second.result) {
                taskResult = tIt->second.result.value_or(Json(nullptr));
            }
            for (const auto &id : ro->state().entryOrder) {
                const auto eIt = ro->state().entries.find(id);
                if (eIt == ro->state().entries.end() || eIt->second.kind != "tool_result") {
                    continue;
                }
                const Json *toolUseId = eIt->second.body.find("toolUseId");
                if (toolUseId != nullptr && toolUseId->isString() &&
                    toolUseId->asString() == "cm-replay") {
                    const Json *c = eIt->second.body.find("content");
                    if (c != nullptr && c->isString()) content = c->asString();
                }
            }
        }
        check(content == "r:REPLAYED:1:hello-codemode", "codemode.replay_continues_after_cache");
        const Json *details = taskResult.isObject() ? taskResult.find("details") : nullptr;
        const Json *calls =
            details != nullptr && details->isObject() ? details->find("calls") : nullptr;
        check(calls != nullptr && calls->isArray() && calls->asArray().size() == 2 &&
                  calls->asArray()[0].find("name")->asString() == "Read" &&
                  calls->asArray()[1].find("name")->asString() == "Read",
              "codemode.replay_calls_manifest");
    }

    // 6) 分支分歧：同 ordinal 不同参数/工具 → codemode_replay_diverged。
    {
        const std::string divSession = createSession(*host, work);
        const std::string code = "return (await tools.Read({path:'data.txt'})).output;";
        const Json args = objectOf({{"code", Json(code)}});
        const Json otherArgs = objectOf({{"path", Json("other.txt")}});
        const Json cachedResult = objectOf({{"output", Json("wrong")}, {"isError", Json(false)}});
        std::vector<Op> effects;
        effects.emplace_back(
            resultEffect("<tid>:run:0#0", cachedResult, "Read", argsDigest(otherArgs)));
        const std::string tid =
            createRunningTaskWithEffects(root, divSession, "cm-diverge", args, std::move(effects));
        check(!tid.empty(), "codemode.diverge_setup");
        (void)waitTask(*host, root, divSession, tid, "cm-diverge",
                       thinking::test::scaledTimeout(5000));
        SessionStore checkStore(root);
        auto ro = checkStore.openReadOnly(divSession);
        bool sawDiverged = false;
        if (ro) {
            for (const auto &id : ro->state().entryOrder) {
                const auto eIt = ro->state().entries.find(id);
                if (eIt == ro->state().entries.end() || eIt->second.kind != "tool_result") continue;
                const Json *toolUseId = eIt->second.body.find("toolUseId");
                if (toolUseId != nullptr && toolUseId->isString() &&
                    toolUseId->asString() == "cm-diverge") {
                    const Json *c = eIt->second.body.find("content");
                    if (c != nullptr && c->isString() &&
                        c->asString().contains("codemode_replay_diverged")) {
                        sawDiverged = true;
                    }
                }
            }
        }
        check(sawDiverged, "codemode.replay_diverged_error");
    }

    // 7) atMostOnce uncertain：已有 intent 无 result → 返回 uncertain 不执行工具。
    {
        const std::string uncSession = createSession(*host, work);
        const std::string marker = work + "/uncertain-should-not-exist";
        std::filesystem::remove(marker);
        const std::string command = "touch '" + marker + "'";
        const std::string code = "const r = await tools.Bash({command:" + canonical(Json(command)) +
                                 "});\n"
                                 "return 'u:' + r.output + ':' + String(r.isError) + ':' + "
                                 "JSON.stringify(r.details || {});";
        const Json args = objectOf({{"code", Json(code)}});
        EffectOp intent;
        intent.phase = "intent";
        intent.key = "<tid>:run:0#0";
        intent.cls = "atMostOnce";
        intent.kind = "tool:Bash";
        intent.hasArgs = true;
        intent.args = objectOf({{"command", Json(command)}});
        std::vector<Op> effects;
        effects.emplace_back(intent);
        const std::string tid = createRunningTaskWithEffects(root, uncSession, "cm-uncertain", args,
                                                             std::move(effects));
        check(!tid.empty(), "codemode.uncertain_setup");
        (void)waitTask(*host, root, uncSession, tid, "cm-uncertain",
                       thinking::test::scaledTimeout(5000));
        SessionStore checkStore(root);
        auto ro = checkStore.openReadOnly(uncSession);
        std::string content;
        Json taskResult = Json(nullptr);
        if (ro) {
            const auto tIt = ro->state().tasks.find(tid);
            if (tIt != ro->state().tasks.end() && tIt->second.result) {
                taskResult = tIt->second.result.value_or(Json(nullptr));
            }
            for (const auto &id : ro->state().entryOrder) {
                const auto eIt = ro->state().entries.find(id);
                if (eIt == ro->state().entries.end() || eIt->second.kind != "tool_result") continue;
                const Json *toolUseId = eIt->second.body.find("toolUseId");
                if (toolUseId != nullptr && toolUseId->isString() &&
                    toolUseId->asString() == "cm-uncertain") {
                    const Json *c = eIt->second.body.find("content");
                    if (c != nullptr && c->isString()) content = c->asString();
                }
            }
        }
        check(content.contains("u:effect_uncertain:true:") && content.contains("uncertain"),
              "codemode.uncertain_result_returned");
        check(!std::filesystem::exists(marker), "codemode.uncertain_not_executed");
        const Json *details = taskResult.isObject() ? taskResult.find("details") : nullptr;
        const Json *calls =
            details != nullptr && details->isObject() ? details->find("calls") : nullptr;
        check(calls != nullptr && calls->isArray() && calls->asArray().size() == 1 &&
                  calls->asArray()[0].find("status")->asString() == "uncertain",
              "codemode.uncertain_manifest_status");
    }

    // 8) 输出上限：codemode 大输出经 spill 落盘 locator。
    {
        const std::string bigSession = createSession(*host, work);
        auto big = runTool(*host, root, bigSession, "cm-big", "codemode",
                           objectOf({{"code", Json("return 'z'.repeat(40000);")}}));
        check(!big.isError && big.contentText.starts_with(std::string(30000, 'z')) &&
                  big.contentText.contains("[output spilled to artifact "),
              "codemode.output_spilled");
        const std::string spillMarker = "output spilled to artifact ";
        const std::size_t markerPos = big.contentText.find(spillMarker);
        std::string spillId;
        if (markerPos != std::string::npos) {
            spillId = big.contentText.substr(markerPos + spillMarker.size(), 16);
        }
        const std::string artifact =
            store.sessionPath(bigSession) + "/artifacts/" + spillId + ".txt";
        auto fullArtifact = thinking::kernel::readWholeFile(artifact);
        check(spillId.size() == 16 && fullArtifact.has_value() &&
                  *fullArtifact == std::string(40000, 'z'),
              "codemode.output_spill_artifact_written");
    }

    check(host->shutdown().has_value(), "codemode.shutdown");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
