#include "runtime/host/execution.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "kernel/common/hash.h"
#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/effect/journal.h"
#include "kernel/signal/sha256.h"
#include "kernel/state/apply.h"
#include "kernel/state/fold.h"
#include "kernel/task/catalog.h"
#include "kernel/task/scheduler.h"
#include "kernel/task/step.h"
#include "kernel/view/parent_chain.h"
#include "runtime/effect/crypto_provider.h"
#include "runtime/effect/fs_provider.h"
#include "runtime/effect/granted_provider.h"
#include "runtime/effect/net_provider.h"
#include "runtime/effect/process_provider.h"
#include "runtime/js/registry.h"
#include "runtime/js/sandbox/codemode.h"
#include "runtime/llm/stream.h"
#include "runtime/textfile/hashline.h"

namespace thinking::runtime {

namespace {

using kernel::applyOutcome;
using kernel::EffectCallOptions;
using kernel::EffectExecution;
using kernel::EffectJournal;
using kernel::EffectOp;
using kernel::EffectRecord;
using kernel::EffectResult;
using kernel::Error;
using kernel::Json;
using kernel::objectOf;
using kernel::Op;
using kernel::Outcome;
using kernel::OutcomeKind;
using kernel::ReplayClass;
using kernel::Scheduler;
using kernel::SchedulerOptions;
using kernel::Session;
using kernel::SessionState;
using kernel::StepRequest;
using kernel::TaskDefMeta;
using kernel::TaskOp;

class RegistryTaskCatalog final : public kernel::TaskCatalog {
public:
    explicit RegistryTaskCatalog(const Registry &registry) : m_registry(&registry) {}

    std::optional<TaskDefMeta> find(std::string_view name,
                                    std::string_view version) const override {
        for (const auto &extension : m_registry->extensions()) {
            for (const auto &task : extension.definition.tasks) {
                if (task.name == name && task.version == version) {
                    TaskDefMeta meta;
                    meta.name = task.name;
                    meta.version = task.version;
                    meta.phases = task.phases;
                    meta.extensionName = extension.name;
                    return meta;
                }
            }
        }
        return std::nullopt;
    }

private:
    const Registry *m_registry;
};

const ExtensionMeta *extensionForTask(const Registry &registry, std::string_view name,
                                      std::string_view version) {
    for (const auto &extension : registry.extensions()) {
        for (const auto &task : extension.definition.tasks) {
            if (task.name == name && task.version == version) return &extension;
        }
    }
    return nullptr;
}

Json buildSessionSnapshot(const HostCommandContext &context, const std::string &sessionId,
                          const SessionState &state) {
    auto effective = kernel::composeEffectiveState(*context.store, sessionId, state);
    const kernel::SessionState &effectiveState =
        effective && effective->has_value() ? (*effective).value() : state;
    Json snapshot = kernel::stateToJson(effectiveState);
    if (snapshot.isObject()) {
        snapshot.asObject().emplace("sessionId", Json(sessionId));
        snapshot.asObject().emplace("sessionDir", Json(context.store->sessionPath(sessionId)));
        Json registrySnapshot = context.registry.snapshot();
        Json dynamicSnapshot = context.mcp.dynamicRegistrySnapshot(sessionId);
        if (registrySnapshot.isArray() && dynamicSnapshot.isArray()) {
            for (auto &item : dynamicSnapshot.asArray()) registrySnapshot.asArray().push_back(item);
        }
        snapshot.asObject().emplace("registry", std::move(registrySnapshot));
        const char *home = std::getenv("HOME");
        snapshot.asObject().emplace(
            "host",
            objectOf({{"platform", Json(context.hostPlatform)},
                      {"shell", Json(context.hostShell)},
                      {"home", Json(home != nullptr ? std::string(home) : std::string())}}));
    }
    return snapshot;
}

std::expected<void, Error> commitOps(Session &session, std::vector<Op> ops) {
    auto committed = session.commit(std::move(ops));
    if (!committed) return std::unexpected(committed.error());
    return {};
}

std::expected<void, Error> failTask(Session &session, const std::string &taskId,
                                    const std::string &error, const std::string &errorKind) {
    TaskOp op;
    op.type = "fail";
    op.id = taskId;
    op.error = error.empty() ? "failed" : error;
    op.errorKind = errorKind.empty() ? "failed" : errorKind;
    return commitOps(session, {Op{op}});
}

void appendRegistrySourceScript(std::string &script, const std::string &source) {
    script.append("globalThis.__thinkingCapturedDefinition = undefined;\n");
    script.append("(() => {\n");
    script.append(source);
    script.append(
        "\n;const __thinkingOne = (typeof __thinkingExtension !== \"undefined\" && "
        "__thinkingExtension && __thinkingExtension.default) ? "
        "__thinkingExtension.default : globalThis.__thinkingCapturedDefinition;\n");
    script.append("if (__thinkingOne) __thinkingDefs.push(__thinkingOne);\n");
    script.append("})();\n");
}

std::string buildRegistryContextScript(const Registry &registry,
                                       const std::vector<std::string> &extraSources = {}) {
    std::string script;
    script.append("const __thinkingDefs = [];\n");
    for (const auto &extension : registry.extensions()) {
        appendRegistrySourceScript(script, extension.source);
    }
    for (const auto &source : extraSources) {
        appendRegistrySourceScript(script, source);
    }
    script.append("const __thinkingCtx = globalThis.ctx;\n");
    script.append("const __thinkingFindTool = (name) => {\n");
    script.append("  for (const def of __thinkingDefs) {\n");
    script.append(
        "    for (const tool of (def.tools || [])) { if (tool && tool.name === name) "
        "return tool; }\n");
    script.append("  }\n");
    script.append("  return null;\n");
    script.append("};\n");
    script.append("__thinkingCtx.callTool = async (name, args) => {\n");
    script.append("  const tool = __thinkingFindTool(name);\n");
    script.append(
        "  if (!tool || typeof tool.execute !== 'function') throw new Error('tool "
        "not found: ' + name);\n");
    script.append("  try {\n");
    script.append("    const result = await tool.execute(args, __thinkingCtx);\n");
    script.append("    if (result === undefined || result === null) return { output: '' };\n");
    script.append("    if (typeof result === 'string') return { output: result };\n");
    script.append("    return result;\n");
    script.append("  } catch (err) {\n");
    script.append("    const message = err && err.message ? err.message : String(err);\n");
    script.append("    return { output: message, isError: true };\n");
    script.append("  }\n");
    script.append("};\n");
    script.append("__thinkingCtx.toolInfo = (name) => {\n");
    script.append("  const tool = __thinkingFindTool(name);\n");
    script.append("  if (!tool) return null;\n");
    script.append(
        "  return { name: tool.name, description: tool.description || '', readOnly: "
        "tool.readOnly === true, requiresApproval: tool.requiresApproval === true, "
        "requires: Array.isArray(tool.requires) ? tool.requires : [] };\n");
    script.append("};\n");
    script.append("__thinkingCtx.toolPaths = (name, args) => {\n");
    script.append("  const tool = __thinkingFindTool(name);\n");
    script.append("  if (!tool || typeof tool.mutatesThroughPaths !== 'function') return [];\n");
    script.append("  try {\n");
    script.append("    const raw = tool.mutatesThroughPaths(args);\n");
    script.append("    if (!Array.isArray(raw)) return [];\n");
    script.append(
        "    return Array.from(new Set(raw.filter((x) => typeof x === 'string'))).sort();\n");
    script.append("  } catch (err) { return []; }\n");
    script.append("};\n");
    script.append("__thinkingCtx.runWraps = async (target, hook, payload, finalFn) => {\n");
    script.append("  const wraps = [];\n");
    script.append("  for (const def of __thinkingDefs) {\n");
    script.append("    for (const wrap of (def.wraps || [])) {\n");
    script.append(
        "      if (wrap && wrap.target === target && wrap.hook === hook && typeof "
        "wrap.run === 'function') wraps.push(wrap.run);\n");
    script.append("    }\n");
    script.append("  }\n");
    script.append("  let next = finalFn;\n");
    script.append("  for (let i = wraps.length - 1; i >= 0; --i) {\n");
    script.append("    const run = wraps[i];\n");
    script.append("    const inner = next;\n");
    script.append("    next = () => run(__thinkingCtx, payload, inner);\n");
    script.append("  }\n");
    script.append("  return await next();\n");
    script.append("};\n");
    script.append("__thinkingCtx.renderRegistrySections = async () => {\n");
    script.append("  const __sections = [];\n");
    script.append("  for (const def of __thinkingDefs) {\n");
    script.append("    for (const section of (def.sections || [])) {\n");
    script.append(
        "      if (section && typeof section.name === 'string' && typeof "
        "section.render === 'function') __sections.push({ def, section });\n");
    script.append("    }\n");
    script.append("  }\n");
    script.append("  __sections.sort((a, b) => {\n");
    script.append("    const ao = typeof a.section.order === 'number' ? a.section.order : 0;\n");
    script.append("    const bo = typeof b.section.order === 'number' ? b.section.order : 0;\n");
    script.append("    if (ao !== bo) return ao - bo;\n");
    script.append("    if (a.def.name !== b.def.name) return a.def.name < b.def.name ? -1 : 1;\n");
    script.append(
        "    return a.section.name < b.section.name ? -1 : a.section.name > b.section.name ? 1 : "
        "0;\n");
    script.append("  });\n");
    script.append("  const __out = [];\n");
    script.append("  for (const item of __sections) {\n");
    script.append(
        "    const text = await item.section.render({ session: __thinkingCtx.session, ctx: "
        "__thinkingCtx });\n");
    script.append("    if (typeof text === 'string' && text !== '') {\n");
    script.append(
        "      __out.push({ name: item.section.name, origin: item.def.name, order: "
        "typeof item.section.order === 'number' ? item.section.order : 0, text });\n");
    script.append("    }\n");
    script.append("  }\n");
    script.append("  return __out;\n");
    script.append("};\n");
    script.append("__thinkingCtx.registryTools = () => {\n");
    script.append("  const __tools = [];\n");
    script.append("  for (const def of __thinkingDefs) {\n");
    script.append("    for (const tool of (def.tools || [])) {\n");
    script.append("      if (!tool || typeof tool.name !== 'string') continue;\n");
    script.append(
        "      const replay = tool.replay && typeof tool.replay === 'object' ? tool.replay : "
        "{};\n");
    script.append(
        "      const outputSchema = tool.outputSchema && typeof tool.outputSchema === 'object' ? "
        "tool.outputSchema : null;\n");
    script.append(
        "      __tools.push({ name: tool.name, origin: def.name, description: typeof "
        "tool.description === 'string' ? tool.description : '', parameters: tool.parameters || {}, "
        "requires: Array.isArray(tool.requires) ? tool.requires : [], readOnly: tool.readOnly === "
        "true, requiresApproval: tool.requiresApproval === true, replayClass: replay.class || "
        "'pure', outputSchema: outputSchema });\n");
    script.append("    }\n");
    script.append("  }\n");
    script.append("  __tools.sort((a, b) => a.name < b.name ? -1 : a.name > b.name ? 1 : 0);\n");
    script.append("  return __tools;\n");
    script.append("};\n");
    return script;
}

std::string taskPhaseScript(const Registry &registry, const std::string &taskName,
                            const std::string &taskVersion, const std::string &phase,
                            const std::vector<std::string> &extraSources = {}) {
    std::string script = buildRegistryContextScript(registry, extraSources);
    script.append("let __thinkingTask = null;\n");
    script.append("for (const def of __thinkingDefs) {\n");
    script.append("  for (const task of (def.tasks || [])) {\n");
    script.append("    if (task && task.name === ");
    script.append(kernel::canonical(Json(taskName)));
    script.append(" && task.version === ");
    script.append(kernel::canonical(Json(taskVersion)));
    script.append(") __thinkingTask = task;\n");
    script.append("  }\n");
    script.append("}\n");
    script.append("if (!__thinkingTask) throw new Error('task definition missing');\n");
    script.append(
        "const __thinkingPhaseFn = __thinkingTask.phases && "
        "__thinkingTask.phases[");
    script.append(kernel::canonical(Json(phase)));
    script.append("];\n");
    script.append(
        "if (typeof __thinkingPhaseFn !== 'function') throw new Error('task phase "
        "missing');\n");
    script.append("return await __thinkingPhaseFn(__thinkingCtx, __thinkingCtx.checkpoint);\n");
    return script;
}

std::string toolExecutionScript(const Registry &registry, const std::string &toolName,
                                const Json &args,
                                const std::vector<std::string> &extraSources = {}) {
    std::string script = buildRegistryContextScript(registry, extraSources);
    script.append("const __result = await __thinkingCtx.callTool(");
    script.append(kernel::canonical(Json(toolName)));
    script.append(", ");
    script.append(kernel::canonical(args));
    script.append(");\nreturn { kind: \"done\", result: __result };\n");
    return script;
}

std::string commandExecutionScript(const Registry &registry, const std::string &command,
                                   const Json &args,
                                   const std::vector<std::string> &extraSources = {}) {
    std::string script = buildRegistryContextScript(registry, extraSources);
    script.append("let __thinkingCmd = null;\n");
    script.append("for (const def of __thinkingDefs) {\n");
    script.append("  for (const cmd of (def.commands || [])) {\n");
    script.append("    if (cmd && cmd.name === ");
    script.append(kernel::canonical(Json(command)));
    script.append(") __thinkingCmd = cmd;\n");
    script.append("  }\n}\n");
    script.append(
        "if (!__thinkingCmd || typeof __thinkingCmd.run !== 'function') throw new Error('command "
        "handler missing');\n");
    script.append("const __cmdResult = await __thinkingCmd.run(__thinkingCtx, ");
    script.append(kernel::canonical(args));
    script.append(");\n");
    script.append(
        "return { kind: \"done\", result: __cmdResult && typeof __cmdResult === 'object' && "
        "\"result\" in __cmdResult ? __cmdResult.result : __cmdResult };\n");
    return script;
}

kernel::Outcome parseOutcome(const Json &value, std::vector<Op> draftOps) {
    kernel::Outcome outcome;
    outcome.draftOps = std::move(draftOps);
    const Json *kind = value.find("kind");
    if (kind != nullptr && kind->isString()) {
        const auto &text = kind->asString();
        if (text == "failed")
            outcome.kind = OutcomeKind::Failed;
        else if (text == "waiting")
            outcome.kind = OutcomeKind::Waiting;
        else if (text == "sleeping")
            outcome.kind = OutcomeKind::Sleeping;
        else if (text == "yield")
            outcome.kind = OutcomeKind::Yield;
        else
            outcome.kind = OutcomeKind::Done;
    }
    if (const Json *result = value.find("result"); result != nullptr && !result->isNull()) {
        outcome.result = *result;
    }
    if (const Json *error = value.find("error"); error != nullptr && error->isString()) {
        outcome.error = error->asString();
    }
    if (const Json *checkpoint = value.find("checkpoint");
        checkpoint != nullptr && checkpoint->isObject()) {
        outcome.checkpoint = *checkpoint;
    }
    if (const Json *waiting = value.find("waitingOn"); waiting != nullptr && waiting->isArray()) {
        for (const auto &item : waiting->asArray()) {
            if (item.isString()) outcome.waitingOn.push_back(item.asString());
        }
    }
    if (const Json *until = value.find("until"); until != nullptr && until->isInt()) {
        outcome.until = until->asInt();
    }
    if (const Json *nextPhase = value.find("nextPhase");
        nextPhase != nullptr && nextPhase->isString()) {
        outcome.nextPhase = nextPhase->asString();
    } else if (const Json *phase = value.find("phase"); phase != nullptr && phase->isString()) {
        outcome.nextPhase = phase->asString();
    }
    return outcome;
}

std::string sessionRunId(const SessionState &state) {
    const auto it = state.docs.find("live");
    if (it == state.docs.end() || !it->second.value.isObject()) return "stream";
    const Json *runId = it->second.value.find("runId");
    if (runId == nullptr || !runId->isString() || runId->asString().empty()) return "stream";
    return runId->asString();
}

std::string sessionCwdOf(const SessionState &state) {
    const auto it = state.docs.find("meta");
    if (it == state.docs.end() || !it->second.value.isObject()) return "";
    const Json *cwd = it->second.value.find("cwd");
    return cwd != nullptr && cwd->isString() ? cwd->asString() : "";
}

Json buildSessionConfig(const HostCommandContext &context, const std::string &sessionId,
                        const SessionState &state) {
    Json::Object config;
    auto setEnv = [&config](const char *name, const char *key) {
        const char *value = std::getenv(name);
        if (value != nullptr && *value != '\0') config.insert_or_assign(key, Json(value));
    };
    setEnv("OPENCODE_CONSOLE_BASE", "opencodeConsoleBase");
    setEnv("THINKING_OPENCODE_CONSOLE_BASE", "opencodeConsoleBase");
    setEnv("OPENCODE_GO_BASE", "opencodeGoBase");
    setEnv("THINKING_OPENCODE_GO_BASE", "opencodeGoBase");
    setEnv("OPENCODE_ZEN_BASE", "opencodeZenBase");
    setEnv("THINKING_OPENCODE_ZEN_BASE", "opencodeZenBase");
    setEnv("OPENCODE_AUTH_STORE", "opencodeAuthStore");
    setEnv("OPENCODE_AUTH_CONTENT", "opencodeAuthContent");
    setEnv("OPENCODE_API_KEY", "opencodeApiKey");
    setEnv("OPENCODE_MODELS_CACHE_PATH", "opencodeModelsCachePath");
    auto mergeFields = [&config](const Json &object) {
        if (!object.isObject()) return;
        for (const auto &[key, value] : object.asObject()) {
            if (value.isString())
                config.insert_or_assign(key, value);
            else if (value.isBool())
                config.insert_or_assign(key, Json(value.asBool() ? "true" : "false"));
            else if (value.isInt())
                config.insert_or_assign(key, Json(std::to_string(value.asInt())));
        }
    };
    for (const char *docName : {"x.providers", "x.opencode"}) {
        const auto it = state.docs.find(docName);
        if (it == state.docs.end() || !it->second.value.isObject()) continue;
        for (const auto &[key, value] : it->second.value.asObject()) {
            if (key == "opencode" && value.isObject())
                mergeFields(value);
            else if (value.isString())
                config.insert_or_assign(key, value);
            else if (value.isBool())
                config.insert_or_assign(key, Json(value.asBool() ? "true" : "false"));
            else if (value.isInt())
                config.insert_or_assign(key, Json(std::to_string(value.asInt())));
        }
    }
    const auto agentIt = state.docs.find("agent");
    if (agentIt != state.docs.end() && agentIt->second.value.isObject()) {
        const Json &agent = agentIt->second.value;
        for (const char *key : {"model", "provider"}) {
            const Json *value = agent.find(key);
            if (value != nullptr && value->isString() && !value->asString().empty()) {
                config.insert_or_assign(key, *value);
            }
        }
        for (const auto &[key, value] : agent.asObject()) {
            if (key.starts_with("opencode") && value.isString())
                config.insert_or_assign(key, value);
        }
    }
    const std::string sessionDir = context.store->sessionPath(sessionId);
    config.insert_or_assign("sessionPath", Json(sessionDir));
    config.insert_or_assign("sessionDir", Json(sessionDir));
    if (!config.contains("opencodeModelsCachePath")) {
        config.insert_or_assign("opencodeModelsCachePath",
                                Json(sessionDir + "/opencode-models-cache.json"));
    }
    if (context.grantedStores.contains("opencode")) {
        const auto authStore = config.find("opencodeAuthStore");
        if (authStore == config.end() || !authStore->second.isString() ||
            authStore->second.asString().empty()) {
            config.insert_or_assign("opencodeAuthStore", Json("opencode"));
        }
    }
    return Json(std::move(config));
}

EffectContext makeEffectContext(HostCommandContext &context, const Session &session,
                                const std::string &sessionId, const std::string &taskId,
                                std::function<bool()> extraCancelled = {}) {
    EffectContext effectContext;
    effectContext.sessionId = sessionId;
    effectContext.taskId = taskId;
    effectContext.cwd = "/";
    effectContext.cancelled = [&context, sessionId, extraCancelled = std::move(extraCancelled)]() {
        if (context.abortCancelRequested(sessionId)) return true;
        return extraCancelled && extraCancelled();
    };
    if (const auto it = session.state().docs.find("meta");
        it != session.state().docs.end() && it->second.value.isObject()) {
        const Json &meta = it->second.value;
        if (const Json *cwd = meta.find("cwd"); cwd != nullptr && cwd->isString()) {
            effectContext.cwd = cwd->asString();
        }
        if (const Json *mode = meta.find("accessMode"); mode != nullptr && mode->isString()) {
            effectContext.accessMode = mode->asString();
        }
        if (const Json *roots = meta.find("writableRoots"); roots != nullptr && roots->isArray()) {
            for (const auto &root : roots->asArray()) {
                if (root.isString()) effectContext.writableRoots.push_back(root.asString());
            }
        }
    }
    return effectContext;
}

void syncTextfileSnapshots(HostCommandContext &context, const std::string &sessionId,
                           const SessionState &state) {
    auto &store = context.snapshotStore(sessionId);
    const auto it = state.docs.find("textfile");
    if (it == state.docs.end() || !it->second.value.isObject()) return;
    for (const auto &[path, raw] : it->second.value.asObject()) {
        if (!raw.isObject() || path == "todo") continue;
        const Json *tagJson = raw.find("tag");
        if (tagJson == nullptr || !tagJson->isString() || tagJson->asString().empty()) continue;
        const std::string tag = tagJson->asString();
        const Json *provenance = raw.find("provenance");
        const bool authored =
            provenance != nullptr && provenance->isString() && provenance->asString() == "authored";
        std::vector<std::size_t> lines;
        if (const Json *seen = raw.find("seen"); seen != nullptr && seen->isArray()) {
            for (const auto &item : seen->asArray()) {
                if (item.isInt() && item.asInt() > 0) {
                    lines.push_back(static_cast<std::size_t>(item.asInt()));
                }
            }
        }
        // issued 记忆始终从 doc 恢复（即使正文版本已被淘汰）。
        if (const Json *issued = raw.find("issued"); issued != nullptr && issued->isArray()) {
            for (const auto &item : issued->asArray()) {
                if (item.isString() && !item.asString().empty()) {
                    store.RememberIssued(path, item.asString());
                }
            }
        }
        store.RememberIssued(path, tag);
        if (const auto existing = store.ByHash(path, tag); existing.has_value()) {
            // 已有该版本（内存保留或之前从 doc/journal 恢复）：并入 doc 中最新 seen 行；
            // 不覆盖为当前磁盘内容（外部修改不污染已读版本）。
            store.RecordSeenLines(path, tag, lines);
            continue;
        }
        // 首次重建（Host 重启）或新版本：只接受磁盘内容与记录 tag 完全一致的版本；
        // 外部已改动 → 不复原旧正文（fail-closed，保留 issued 记忆即可）。
        auto content = kernel::readWholeFile(path);
        if (!content) continue;
        const std::string normalized = thinking::edit::NormalizeToLf(*content);
        if (thinking::edit::Tag(normalized) != tag) continue;
        if (authored) {
            (void)store.RecordWritten(path, *content);
        } else {
            (void)store.RecordText(path, normalized, {});
            store.RecordSeenLines(path, tag, lines);
        }
    }
}

std::string callIdOfTask(const SessionState &state, const std::string &taskId) {
    const auto it = state.tasks.find(taskId);
    if (it == state.tasks.end()) return "";
    const Json checkpoint = it->second.checkpoint.value_or(Json());
    if (!checkpoint.isObject()) return "";
    const Json *callId = checkpoint.find("callId");
    return callId != nullptr && callId->isString() ? callId->asString() : "";
}

bool isTerminalState(const SessionState &state, bool *okOut = nullptr,
                     std::string *textOut = nullptr) {
    bool hasRootGeneration = false;
    bool rootDone = false;
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        if (task.status == "pending" || task.status == "running" || task.status == "waiting" ||
            task.status == "sleeping" || task.status == "completing") {
            return false;
        }
        if (task.name == "generation" && !task.owner) {
            hasRootGeneration = true;
            if (task.status == "done") rootDone = true;
        }
    }
    if (!hasRootGeneration) return false;
    if (okOut != nullptr) *okOut = rootDone;
    if (textOut != nullptr) {
        std::string text;
        for (const auto &id : state.entryOrder) {
            const auto it = state.entries.find(id);
            if (it == state.entries.end() || it->second.kind != "assistant") continue;
            text.clear();
            const Json *message = it->second.body.find("message");
            const Json *content = message != nullptr ? message->find("content") : nullptr;
            if (content != nullptr && content->isArray()) {
                for (const auto &block : content->asArray()) {
                    if (block.find("type") != nullptr && block.find("type")->asString() == "text" &&
                        block.find("text") != nullptr) {
                        text += block.find("text")->asString();
                    }
                }
            }
        }
        *textOut = text;
    }
    return true;
}

bool isSessionTerminalStore(const kernel::SessionStore &store, const std::string &sessionId) {
    auto ro = store.openReadOnly(sessionId);
    if (!ro) return false;
    return isTerminalState(ro->state());
}

std::string subagentSessionId(const std::string &parentSessionId, const std::string &taskId,
                              const std::string &text) {
    const std::string digest = kernel::sha256Hex(parentSessionId + ":" + taskId + ":" + text);
    const std::string hex = digest.substr(0, 32);
    return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-7" + hex.substr(13, 3) + "-" +
           hex.substr(16, 4) + "-" + hex.substr(20, 12);
}

EffectExecution performSubagentSpawn(HostCommandContext &context, Session &parent,
                                     const std::string &parentSessionId,
                                     const std::string &parentTaskId, const Json &args) {
    const Json *modeArg = args.find("mode");
    const std::string mode =
        modeArg != nullptr && modeArg->isString() ? modeArg->asString() : "fresh";
    const bool background = mode == "background";
    const bool seeded = mode == "history_seeded";
    const Json *taskArg = args.find("task");
    if (taskArg == nullptr || !taskArg->isString() || taskArg->asString().empty()) {
        return EffectExecution{true, Json::object(), ""};
    }
    const std::string text = taskArg->asString();
    const std::string childId = subagentSessionId(parentSessionId, parentTaskId, text);
    const std::string childPath = context.store->sessionPath(childId);
    std::error_code ec;
    if (!std::filesystem::exists(childPath, ec)) {
        auto created = context.store->createSession(childId, context.clock->nowMs());
        if (!created) {
            return EffectExecution{false, Json(), created.error().message};
        }
        auto child = context.store->openWritable(childId);
        if (!child) return EffectExecution{false, Json(), child.error().message};
        const Json *parentMeta = nullptr;
        if (const auto metaIt = parent.state().docs.find("meta");
            metaIt != parent.state().docs.end() && metaIt->second.value.isObject()) {
            parentMeta = &metaIt->second.value;
        }
        std::string title = "Subagent";
        std::string cwd = "/";
        std::string accessMode = "full";
        std::string approvalMode = "auto";
        Json::Array writableRoots;
        if (parentMeta != nullptr) {
            if (const Json *v = parentMeta->find("title"); v && v->isString())
                title = v->asString();
            if (const Json *v = parentMeta->find("cwd"); v && v->isString()) cwd = v->asString();
            if (const Json *v = parentMeta->find("accessMode"); v && v->isString()) {
                accessMode = v->asString();
            }
            if (const Json *v = parentMeta->find("approvalMode"); v && v->isString()) {
                approvalMode = v->asString();
            }
            if (const Json *v = parentMeta->find("writableRoots"); v && v->isArray()) {
                writableRoots = v->asArray();
            }
        }
        const Json *nameArg = args.find("name");
        if (nameArg != nullptr && nameArg->isString() && !nameArg->asString().empty()) {
            title = nameArg->asString();
        }
        Json::Object childMeta{
            {"sessionId", Json(childId)},
            {"title", Json(title)},
            {"cwd", Json(cwd)},
            {"writableRoots", Json(std::move(writableRoots))},
            {"accessMode", Json(accessMode)},
            {"approvalMode", Json(approvalMode)},
            {"createdAt", Json(context.clock->nowMs())},
            {"parent", Json(parentSessionId)},
            {"ownerTaskId", Json(parentTaskId)},
        };
        if (seeded && parent.state().head) {
            childMeta.emplace("forkedFrom", Json(*parent.state().head));
        } else {
            childMeta.emplace("forkedFrom", Json(nullptr));
        }
        std::vector<Op> ops;
        ops.emplace_back(kernel::DocOp{"meta", 1, Json(std::move(childMeta))});
        if (const auto agentIt = parent.state().docs.find("agent");
            agentIt != parent.state().docs.end() && agentIt->second.value.isObject()) {
            ops.emplace_back(kernel::DocOp{"agent", 1, agentIt->second.value});
        }
        for (const char *docName : {"x.generation.llm", "x.compaction"}) {
            const auto docIt = parent.state().docs.find(docName);
            if (docIt != parent.state().docs.end()) {
                ops.emplace_back(kernel::DocOp{docName, docIt->second.v, docIt->second.value});
            }
        }
        if (seeded) {
            for (const auto &entryId : parent.state().entryOrder) {
                const auto entryIt = parent.state().entries.find(entryId);
                if (entryIt == parent.state().entries.end()) continue;
                const std::string &kind = entryIt->second.kind;
                if (kind != "user" && kind != "assistant" && kind != "tool_result") continue;
                kernel::EntryOp entry;
                entry.kind = kind;
                entry.body = entryIt->second.body;
                ops.emplace_back(entry);
            }
        }
        Json inbox = kernel::arrayOf({objectOf({{"id", Json("inbox-1")},
                                                {"kind", Json("prompt")},
                                                {"content", Json(text)},
                                                {"seq", Json(1)},
                                                {"state", Json("queued")}})});
        ops.emplace_back(kernel::DocOp{"inbox", 1, Json(std::move(inbox))});
        TaskOp create;
        create.type = "create";
        create.id = "t-1-0";
        create.name = "generation";
        create.version = "0.1.0";
        create.phase = "prepare";
        ops.emplace_back(create);
        auto committed = child->commit(std::move(ops));
        if (!committed) return EffectExecution{false, Json(), committed.error().message};
    }
    Json result = objectOf({{"sessionId", Json(childId)},
                            {"taskId", Json("t-1-0")},
                            {"mode", Json(mode)},
                            {"background", Json(background)}});
    return EffectExecution{true, std::move(result), ""};
}

EffectExecution performSubagentRead(HostCommandContext &context, const Json &args) {
    const Json *sessionArg = args.find("sessionId");
    if (sessionArg == nullptr || !sessionArg->isString()) {
        return EffectExecution{false, Json(), "subagent.read sessionId required"};
    }
    const std::string childId = sessionArg->asString();
    auto ro = context.store->openReadOnly(childId);
    if (!ro) {
        return EffectExecution{
            true, objectOf({{"sessionId", Json(childId)}, {"terminal", Json(false)}}), ""};
    }
    bool ok = false;
    std::string text;
    const bool terminal = isTerminalState(ro->state(), &ok, &text);
    return EffectExecution{true,
                           objectOf({{"sessionId", Json(childId)},
                                     {"terminal", Json(terminal)},
                                     {"ok", Json(ok)},
                                     {"text", Json(text)}}),
                           ""};
}

const ToolDefMeta *findRegistryTool(const Registry &registry, std::string_view name) {
    for (const auto &extension : registry.extensions()) {
        for (const auto &tool : extension.definition.tools) {
            if (tool.name == name) return &tool;
        }
    }
    return nullptr;
}

Json buildToolInfos(const Registry &registry) {
    struct Entry {
        std::string name;
        Json value;
    };
    std::vector<Entry> entries;
    for (const auto &extension : registry.extensions()) {
        for (const auto &tool : extension.definition.tools) {
            Json::Array required;
            for (const auto &item : tool.requirements) required.emplace_back(item);
            entries.push_back(
                Entry{tool.name, objectOf({{"name", Json(tool.name)},
                                           {"origin", Json(extension.name)},
                                           {"description", Json(tool.description)},
                                           {"parameters", tool.parameters},
                                           {"replayClass", Json(tool.replayClass)},
                                           {"requires", Json(std::move(required))},
                                           {"readOnly", Json(tool.readOnly)},
                                           {"requiresApproval", Json(tool.requiresApproval)}})});
        }
    }
    std::ranges::sort(entries, [](const Entry &a, const Entry &b) { return a.name < b.name; });
    Json::Array out;
    for (auto &entry : entries) out.push_back(std::move(entry.value));
    return Json(std::move(out));
}

Json uncertainToolResult() {
    return objectOf(
        {{"output", Json("effect_uncertain")},
         {"isError", Json(true)},
         {"details", objectOf({{"uncertain", Json(true)}, {"code", Json("effect_uncertain")}})}});
}

bool nestedIdentityMatches(const EffectRecord &record, const std::string &toolName,
                           const std::string &argsDigest, const Json &args) {
    if (record.hasIntent) {
        if (record.kind != "tool:" + toolName) return false;
        if (kernel::canonical(record.args) != kernel::canonical(args)) return false;
    }
    if (record.result && record.result->ok) {
        const Json &value = record.result->value;
        if (!value.isObject()) return false;
        const Json *tool = value.find("tool");
        const Json *digest = value.find("argsDigest");
        if (tool == nullptr || !tool->isString() || digest == nullptr || !digest->isString()) {
            return false;
        }
        if (tool->asString() != toolName || digest->asString() != argsDigest) return false;
    }
    return true;
}

Json wrapNestedResult(const std::string &toolName, const std::string &argsDigest, Json result) {
    return objectOf({{"tool", Json(toolName)},
                     {"argsDigest", Json(argsDigest)},
                     {"result", std::move(result)}});
}

EffectExecution performHostEffect(HostCommandContext &context, Session &session,
                                  const std::string &sessionId, const std::string &taskId,
                                  const std::string &effectKey, const std::string &kind,
                                  const Json &args, js::JsPool *pool,
                                  std::function<bool()> extraCancelled);

std::expected<Json, Error> performNestedCodemodeTool(
    HostCommandContext &context, Session &session, const std::string &sessionId,
    const std::string &outerTaskId, const std::string &outerKey, std::size_t ordinal,
    const std::string &toolName, const Json &args, js::JsPool *pool,
    std::chrono::steady_clock::time_point deadline, const std::function<bool()> &hostCancelled) {
    const ToolDefMeta *meta = findRegistryTool(context.registry, toolName);
    if (meta == nullptr) {
        return objectOf(
            {{"output", Json("codemode tool not found: " + toolName)}, {"isError", Json(true)}});
    }
    const std::string argsDigest = kernel::sha256Hex(kernel::canonical(args)).substr(0, 16);
    const std::string childKey = outerKey + "#" + std::to_string(ordinal);
    const auto existing = session.state().effects.find(childKey);
    if (existing != session.state().effects.end()) {
        const EffectRecord &record = existing->second;
        if (!nestedIdentityMatches(record, toolName, argsDigest, args)) {
            return std::unexpected(
                Error{"codemode_replay_diverged", "codemode replay diverged at " + childKey});
        }
        if (record.result) {
            const EffectResult &result = *record.result;
            if (result.ok) {
                if (result.value.isObject()) {
                    const Json *value = result.value.find("result");
                    if (value != nullptr) return *value;
                }
                return result.value;
            }
            if (result.uncertain) return uncertainToolResult();
            return std::unexpected(
                Error{result.error.empty() ? "codemode_nested_failed" : result.error,
                      result.error.empty() ? "codemode nested call failed" : result.error});
        }
        if (record.hasIntent && meta->replayClass == "atMostOnce") {
            EffectOp op;
            op.phase = "result";
            op.key = childKey;
            op.ok = false;
            op.error = "effect_uncertain";
            op.uncertain = true;
            auto committed = session.commit({Op{std::move(op)}});
            if (!committed) return std::unexpected(committed.error());
            return uncertainToolResult();
        }
    }

    if (meta->replayClass == "atMostOnce") {
        EffectOp intent;
        intent.phase = "intent";
        intent.key = childKey;
        intent.cls = "atMostOnce";
        intent.kind = "tool:" + toolName;
        intent.hasArgs = true;
        intent.args = args;
        auto committed = session.commit({Op{std::move(intent)}});
        if (!committed) return std::unexpected(committed.error());
    }
    if (pool == nullptr) {
        return std::unexpected(Error{"codemode_error", "JS pool unavailable"});
    }
    auto cancelled = [deadline, hostCancelled]() {
        if (hostCancelled && hostCancelled()) return true;
        return std::chrono::steady_clock::now() >= deadline;
    };
    js::JsStepRequest request;
    request.taskId = outerTaskId;
    request.sessionId = sessionId;
    request.phase = "codemode#" + std::to_string(ordinal);
    request.checkpoint = Json::object();
    request.sessionSnapshot = buildSessionSnapshot(context, sessionId, session.state());
    request.config = buildSessionConfig(context, sessionId, session.state());
    request.nowMs = context.clock->nowMs();
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                               deadline - std::chrono::steady_clock::now())
                               .count();
    request.timeoutMs = std::max<std::int64_t>(1, remaining);
    request.script = toolExecutionScript(context.registry, toolName, args,
                                         context.mcp.dynamicSources(sessionId));
    js::JsStepCallbacks callbacks;
    callbacks.effect = [&context, &session, &sessionId, &outerTaskId, &childKey, pool, &cancelled](
                           const std::string &kind, const Json &effectArgs,
                           const std::string &) -> Json {
        const std::string nestedKey = childKey + ":nested";
        auto effect = performHostEffect(context, session, sessionId, outerTaskId, nestedKey, kind,
                                        effectArgs, pool, cancelled);
        if (effect.ok) {
            return objectOf({{"ok", Json(true)}, {"value", std::move(effect.value)}});
        }
        return objectOf({{"ok", Json(false)}, {"error", Json(effect.error)}});
    };
    auto step = pool->runStep(request, callbacks);
    if (cancelled()) {
        const bool aborted = hostCancelled && hostCancelled();
        return std::unexpected(Error{aborted ? "aborted" : "timeout",
                                     aborted ? "codemode cancelled" : "codemode timed out"});
    }
    Json toolResult = objectOf({{"output", Json("")}, {"isError", Json(false)}});
    std::vector<Op> nestedDraftOps;
    if (!step) {
        if (step.error().code == "aborted" || step.error().code == "timeout") {
            return std::unexpected(step.error());
        }
        toolResult = objectOf({{"output", Json("codemode tool failed: " + step.error().message)},
                               {"isError", Json(true)}});
    } else {
        nestedDraftOps = std::move(step->draftOps);
        const Json *resultValue = step->outcome.find("result");
        if (resultValue != nullptr && resultValue->isObject()) toolResult = *resultValue;
    }
    EffectOp resultOp;
    resultOp.phase = "result";
    resultOp.key = childKey;
    resultOp.ok = true;
    resultOp.hasValue = true;
    resultOp.value = wrapNestedResult(toolName, argsDigest, toolResult);
    std::vector<Op> ops;
    ops.reserve(nestedDraftOps.size() + 1);
    for (auto &op : nestedDraftOps) ops.push_back(std::move(op));
    ops.emplace_back(std::move(resultOp));
    auto committed = session.commit(std::move(ops));
    if (!committed) return std::unexpected(committed.error());
    return toolResult;
}

EffectExecution performCodemodeEffect(HostCommandContext &context, Session &session,
                                      const std::string &sessionId, const std::string &taskId,
                                      const std::string &effectKey, const Json &args,
                                      js::JsPool *pool) {
    const Json *codeArg = args.find("code");
    if (codeArg == nullptr || !codeArg->isString() || codeArg->asString().empty()) {
        return EffectExecution{false, Json(), "code required"};
    }
    std::int64_t timeoutMs = 600000;
    if (const Json *timeoutArg = args.find("timeoutMs");
        timeoutArg != nullptr && timeoutArg->isInt() && timeoutArg->asInt() > 0) {
        timeoutMs = std::min<std::int64_t>(timeoutArg->asInt(), 600000);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    Json store = Json::object();
    if (const auto storeIt = session.state().docs.find("x.codemode.store");
        storeIt != session.state().docs.end() && storeIt->second.value.isObject()) {
        store = storeIt->second.value;
    }
    auto hostCancelled = [&context, &sessionId]() {
        return context.abortCancelRequested(sessionId);
    };
    js::sandbox::CodemodeRequest request;
    request.script = codeArg->asString();
    request.timeoutMs = timeoutMs;
    request.nowMs = context.clock->nowMs();
    request.seed = effectKey;
    request.toolInfos = buildToolInfos(context.registry);
    request.cancelled = hostCancelled;
    request.load = [&store](const std::string &key) {
        if (!store.isObject()) return Json(nullptr);
        const Json *value = store.find(key);
        return value == nullptr ? Json(nullptr) : *value;
    };
    request.store = [&store](const std::string &key, const Json &value) {
        if (!store.isObject()) store = Json::object();
        store.asObject().insert_or_assign(key, value);
    };
    std::size_t ordinal = 0;
    request.callTool = [&context, &session, &sessionId, &taskId, &effectKey, pool, deadline,
                        &hostCancelled, &ordinal](const std::string &name, const Json &callArgs) {
        return performNestedCodemodeTool(context, session, sessionId, taskId, effectKey, ordinal++,
                                         name, callArgs, pool, deadline, hostCancelled);
    };
    auto result = js::sandbox::runCodemode(request);
    if (!result) {
        std::string error = result.error().code;
        if (error != "timeout" && error != "aborted" && error != "codemode_replay_diverged" &&
            !result.error().message.empty()) {
            error += ": " + result.error().message;
        }
        return EffectExecution{false, Json(), std::move(error)};
    }
    Json::Array logs;
    for (const auto &line : result->logs) logs.emplace_back(line);
    Json value = objectOf({{"output", result->output},
                           {"calls", result->calls},
                           {"logs", Json(std::move(logs))},
                           {"store", std::move(store)}});
    return EffectExecution{true, std::move(value), ""};
}

EffectExecution performHostEffect(HostCommandContext &context, Session &session,
                                  const std::string &sessionId, const std::string &taskId,
                                  const std::string &effectKey, const std::string &kind,
                                  const Json &args, js::JsPool *pool,
                                  std::function<bool()> extraCancelled) {
    if (kind == "llm.stream") {
        const std::string runId = sessionRunId(session.state());
        const llm::LlmStreamProvider provider(
            [&context, &sessionId, runId](std::string_view target, std::string_view append) {
                std::string normalized(target);
                if (normalized.starts_with("partial:stream.")) {
                    normalized = "partial:" + runId + "." + normalized.substr(15);
                }
                Json delta = objectOf({{"target", Json(normalized)}, {"append", Json(append)}});
                Json event = objectOf({{"type", Json("live.patch")},
                                       {"session", Json(sessionId)},
                                       {"runId", Json(runId)},
                                       {"seq", Json(static_cast<std::int64_t>(++context.liveSeq))},
                                       {"deltas", Json(Json::Array{std::move(delta)})},
                                       {"committed", Json(false)}});
                context.events->push(std::move(event));
            });
        EffectContext effectContext;
        effectContext.sessionId = sessionId;
        effectContext.taskId = taskId;
        effectContext.cancelled = [&context, &sessionId]() {
            return context.abortCancelRequested(sessionId);
        };
        auto performed = provider.perform(kind, args, effectContext);
        if (!performed) {
            return EffectExecution{false, Json(), performed.error().message};
        }
        Json event = objectOf(
            {{"type", Json("live.close")}, {"session", Json(sessionId)}, {"runId", Json(runId)}});
        context.events->push(std::move(event));
        return EffectExecution{true, *performed, ""};
    }
    if (kind == "crypto.sha256") {
        const Json *text = args.find("text");
        if (text == nullptr || !text->isString()) {
            return EffectExecution{false, Json(), "crypto.sha256 requires text"};
        }
        return EffectExecution{true, objectOf({{"hex", Json(kernel::sha256Hex(text->asString()))}}),
                               ""};
    }
    EffectContext effectContext =
        makeEffectContext(context, session, sessionId, taskId, std::move(extraCancelled));
    if (kind == "net.fetch") {
        NetProvider provider;
        auto performed = provider.perform(kind, args, effectContext);
        if (!performed) {
            return EffectExecution{false, Json(),
                                   performed.error().code + ": " + performed.error().message};
        }
        return EffectExecution{true, *performed, ""};
    }
    if (kind == "crypto.randomBytes") {
        CryptoProvider provider;
        auto performed = provider.perform(kind, args, effectContext);
        if (!performed) {
            return EffectExecution{false, Json(),
                                   performed.error().code + ": " + performed.error().message};
        }
        return EffectExecution{true, *performed, ""};
    }
    if (kind.starts_with("granted.")) {
        std::vector<std::string> files = context.grantedFiles;
        const std::string cachePath =
            context.store->sessionPath(sessionId) + "/opencode-models-cache.json";
        if (std::ranges::find(files, cachePath) == files.end()) files.push_back(cachePath);
        GrantedProvider provider(files, context.grantedStores, context.grantedReadCache);
        auto performed = provider.perform(kind, args, effectContext);
        if (!performed) {
            return EffectExecution{false, Json(),
                                   performed.error().code + ": " + performed.error().message};
        }
        return EffectExecution{true, *performed, ""};
    }
    if (kind == "process.exec") {
        const std::string runId = sessionRunId(session.state());
        const std::string callId = callIdOfTask(session.state(), taskId);
        ProcessProvider provider(
            [&context, &sessionId, runId, callId](std::string_view stream, std::string_view chunk) {
                if (callId.empty() || stream != "stdout" || chunk.empty()) return;
                Json delta = objectOf(
                    {{"target", Json("tools." + callId + ".output")}, {"append", Json(chunk)}});
                Json event = objectOf({{"type", Json("live.patch")},
                                       {"session", Json(sessionId)},
                                       {"runId", Json(runId)},
                                       {"seq", Json(static_cast<std::int64_t>(++context.liveSeq))},
                                       {"deltas", Json(Json::Array{std::move(delta)})},
                                       {"committed", Json(false)}});
                context.events->push(std::move(event));
            });
        auto performed = provider.perform(kind, args, effectContext);
        if (!performed) {
            return EffectExecution{false, Json(),
                                   performed.error().code + ": " + performed.error().message};
        }
        return EffectExecution{true, *performed, ""};
    }
    if (kind.starts_with("fs.")) {
        FsProvider provider;
        auto performed = provider.perform(kind, args, effectContext);
        if (!performed) {
            return EffectExecution{false, Json(),
                                   performed.error().code + ": " + performed.error().message};
        }
        return EffectExecution{true, *performed, ""};
    }
    if (kind == "subagent.spawn") {
        return performSubagentSpawn(context, session, sessionId, taskId, args);
    }
    if (kind == "subagent.read") {
        return performSubagentRead(context, args);
    }
    if (kind == "codemode.exec") {
        return performCodemodeEffect(context, session, sessionId, taskId, effectKey, args, pool);
    }
    if (kind == "mcp.call") {
        context.mcp.ensureDiscovered(sessionId, sessionCwdOf(session.state()));
        auto called = context.mcp.call(sessionId, args);
        if (!called) {
            return EffectExecution{false, Json(),
                                   called.error().code + ": " + called.error().message};
        }
        return EffectExecution{true, *called, ""};
    }
    return EffectExecution{false, Json(), "unsupported_effect: " + kind};
}

struct SessionPassResult {
    bool progressed = false;
    std::optional<std::int64_t> nextWakeAt;
};

std::optional<std::int64_t> earliestSleepingUntil(const SessionState &state) {
    std::optional<std::int64_t> minimum;
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        if (task.status == "sleeping" && task.until) {
            if (!minimum || *task.until < *minimum) minimum = task.until;
        }
    }
    return minimum;
}

SessionPassResult runSessionPass(HostCommandContext &context, const std::string &sessionId,
                                 kernel::SessionStore &store, Clock &clock, js::JsPool &pool,
                                 std::unique_lock<std::mutex> &commandLock) {
    SessionPassResult result;
    auto opened = store.openWritable(sessionId);
    if (!opened) return result;
    Session session = std::move(*opened);
    auto finish = [&result, &session]() {
        result.nextWakeAt = earliestSleepingUntil(session.state());
        return result;
    };
    context.mcp.ensureDiscovered(sessionId, sessionCwdOf(session.state()));
    RegistryTaskCatalog catalog(context.registry);
    // v1 调度语义（ADR 0022 / runtime.md §2）：runtime 线程按序同步执行同一批 step，不跨线程并行。
    // maxParallel 此处作为 scheduler 就绪批上限（最多选中多少待执行请求）；实际执行串行。
    Scheduler scheduler(
        &session.mutableState(),
        [&session](std::vector<Op> ops) -> std::expected<void, Error> {
            auto committed = session.commit(std::move(ops));
            if (!committed) return std::unexpected(committed.error());
            return {};
        },
        SchedulerOptions{8, sessionId},
        [&store](std::string_view childId) {
            return isSessionTerminalStore(store, std::string(childId));
        });
    std::uint64_t beforeSeq = session.state().seq;
    auto requests = scheduler.pump(clock.nowMs());
    if (session.state().seq != beforeSeq) {
        result.progressed = true;
        emitAfterCommit(context, sessionId, session.state());
    }
    if (!requests) return finish();

    // 串行执行本批就绪请求（v1 无 worker 并行；见 ADR 0022）。
    for (const auto &request : *requests) {
        result.progressed = true;
        const auto meta = catalog.find(request.name, request.version);
        if (!meta) {
            auto failed = failTask(session, request.taskId, "task definition missing",
                                   "definition_version_mismatch");
            (void)failed;
            emitAfterCommit(context, sessionId, session.state());
            continue;
        }
        const ExtensionMeta *extension =
            extensionForTask(context.registry, request.name, request.version);
        if (extension == nullptr) {
            auto failed =
                failTask(session, request.taskId, "extension missing", "definition_missing");
            (void)failed;
            emitAfterCommit(context, sessionId, session.state());
            continue;
        }
        if (request.name == "tool") syncTextfileSnapshots(context, sessionId, session.state());
        js::JsStepRequest jsRequest;
        jsRequest.taskId = request.taskId;
        jsRequest.sessionId = sessionId;
        jsRequest.phase = request.phase;
        jsRequest.attempt = request.attempt;
        jsRequest.checkpoint = request.checkpoint ? *request.checkpoint : Json(nullptr);
        jsRequest.sessionSnapshot = buildSessionSnapshot(context, sessionId, session.state());
        jsRequest.config = buildSessionConfig(context, sessionId, session.state());
        jsRequest.nowMs = clock.nowMs();
        jsRequest.script = taskPhaseScript(context.registry, request.name, request.version,
                                           request.phase, context.mcp.dynamicSources(sessionId));
        std::size_t ordinal = 0;
        if (request.checkpoint && request.checkpoint->isObject()) {
            if (const Json *base = request.checkpoint->find("effectBase");
                base != nullptr && base->isInt() && base->asInt() >= 0) {
                ordinal = static_cast<std::size_t>(base->asInt());
            }
        }
        js::JsStepCallbacks callbacks;
        callbacks.sessionSeq = [&session]() -> std::int64_t {
            return static_cast<std::int64_t>(session.state().seq);
        };
        callbacks.cancelled = [&context, &sessionId]() {
            return context.abortCancelRequested(sessionId);
        };
        callbacks.onEvent = [&context, &sessionId](const std::string &type, const Json &payload) {
            context.events->push(objectOf({{"type", Json("event")},
                                           {"session", Json(sessionId)},
                                           {"name", Json(type)},
                                           {"payload", payload}}));
        };
        callbacks.nextEffectOrdinal = [&request, &jsRequest,
                                       &ordinal](const std::string &phase) -> std::int64_t {
            if (phase.empty() || phase == request.phase) {
                return static_cast<std::int64_t>(ordinal);
            }
            // 跨 phase 的下一 ordinal 从本步开始时的已提交快照计算：
            // 目标 phase 不可能在本 step 内产生新 effect（当前 step 只写 request.phase）。
            const std::string prefix = request.taskId + ":" + phase + ":";
            std::int64_t next = 0;
            const Json *effects = jsRequest.sessionSnapshot.isObject()
                                      ? jsRequest.sessionSnapshot.find("effects")
                                      : nullptr;
            if (effects == nullptr || !effects->isObject()) return next;
            for (const auto &[key, value] : effects->asObject()) {
                (void)value;
                if (!key.starts_with(prefix)) continue;
                const std::string_view suffix = std::string_view(key).substr(prefix.size());
                if (suffix.empty()) continue;
                std::int64_t parsed = 0;
                bool digits = true;
                for (const char c : suffix) {
                    if (c < '0' || c > '9') {
                        digits = false;
                        break;
                    }
                    parsed = parsed * 10 + static_cast<std::int64_t>(c - '0');
                }
                if (digits) next = std::max(next, parsed + 1);
            }
            return next;
        };
        callbacks.effect = [&context, &session, &sessionId, &request, &ordinal, &pool](
                               const std::string &kind, const Json &args,
                               const std::string &cls) -> Json {
            // step 在 commandMutex 外执行；effect 的 journal 短提交重新加锁，
            // 长活 performHostEffect 期间释放锁让 submit 可立即登记 steer/abort。
            std::unique_lock<std::mutex> effectLock(context.commandMutex);
            const std::string key = kernel::effectKey(request.taskId, request.phase, ordinal++);
            EffectCallOptions options;
            options.cls = kernel::parseReplayClass(cls);
            EffectJournal journal(
                &session.mutableState(),
                [&session](std::vector<Op> ops) -> std::expected<void, Error> {
                    auto committed = session.commit(std::move(ops));
                    if (!committed) return std::unexpected(committed.error());
                    return {};
                },
                [&context, &session, &sessionId, &request, &pool, &effectLock](
                    const std::string &effectKind, const Json &effectArgs,
                    const std::string &effectKey) {
                    effectLock.unlock();
                    auto performed =
                        performHostEffect(context, session, sessionId, request.taskId, effectKey,
                                          effectKind, effectArgs, &pool, {});
                    effectLock.lock();
                    return performed;
                });
            auto called = journal.call(key, kind, args, options);
            if (!called) {
                std::string message = called.error().message;
                return objectOf({{"ok", Json(false)}, {"error", Json(message)}});
            }
            if (called->ok) {
                return objectOf(
                    {{"ok", Json(true)}, {"value", called->value}, {"hit", Json(called->hit)}});
            }
            Json::Object response{{"ok", Json(false)}, {"error", Json(called->error)}};
            if (called->uncertain) response.emplace("uncertain", Json(true));
            if (called->skipped) response.emplace("skipped", Json(true));
            return Json(std::move(response));
        };
        thinking::edit::SnapshotStore::Scope snapshotScope(&context.snapshotStore(sessionId));
        context.activeStepSession = sessionId;
        commandLock.unlock();
        auto step = pool.runStep(jsRequest, callbacks);
        commandLock.lock();
        context.activeStepSession.clear();
        if (context.abortCancelRequested(sessionId)) {
            result.progressed = true;
            return finish();
        }
        if (!step) {
            std::string message = step.error().code + ": " + step.error().message;
            auto failed = failTask(session, request.taskId, message, "failed");
            (void)failed;
            emitAfterCommit(context, sessionId, session.state());
            continue;
        }
        kernel::Outcome outcome = parseOutcome(step->outcome, std::move(step->draftOps));
        auto ops = applyOutcome(session.state(), catalog, request.taskId, request.attempt, outcome);
        if (!ops) {
            auto failed = failTask(session, request.taskId, ops.error().message, ops.error().code);
            (void)failed;
            emitAfterCommit(context, sessionId, session.state());
            continue;
        }
        auto committed = session.commit(std::move(*ops));
        if (!committed) {
            auto failed = failTask(session, request.taskId, committed.error().message, "failed");
            (void)failed;
        }
        emitAfterCommit(context, sessionId, session.state());
    }
    return finish();
}

}  // namespace

std::expected<Json, Error> invokeExtensionCommand(HostCommandContext &context,
                                                  const std::string &sessionId,
                                                  const std::string &command, const Json &args) {
    if (context.readOnlySessions.contains(sessionId)) {
        return std::unexpected(Error{"read_only", "session opened read-only"});
    }
    if (context.registry.findCommand(command) == nullptr) {
        return std::unexpected(Error{"unknown_command", "unknown command " + command});
    }
    if (context.pool == nullptr) {
        return std::unexpected(Error{"runtime_unavailable", "JS pool unavailable"});
    }
    auto opened = context.store->openWritable(sessionId);
    if (!opened) return std::unexpected(opened.error());
    kernel::Session session = std::move(*opened);
    const std::string taskId = "cmd-" + std::to_string(++context.commandSeq) + "-" + sessionId;
    js::JsStepRequest request;
    request.taskId = taskId;
    request.sessionId = sessionId;
    request.phase = "run";
    request.checkpoint = Json::object();
    request.sessionSnapshot = buildSessionSnapshot(context, sessionId, session.state());
    request.config = buildSessionConfig(context, sessionId, session.state());
    request.script = commandExecutionScript(context.registry, command, args,
                                            context.mcp.dynamicSources(sessionId));
    request.nowMs = context.clock->nowMs();
    std::size_t ordinal = 0;
    js::JsStepCallbacks callbacks;
    callbacks.sessionSeq = [&session]() -> std::int64_t {
        return static_cast<std::int64_t>(session.state().seq);
    };
    callbacks.cancelled = [&context, &sessionId]() {
        return context.abortCancelRequested(sessionId);
    };
    callbacks.onEvent = [&context, &sessionId](const std::string &type, const Json &payload) {
        context.events->push(objectOf({{"type", Json("event")},
                                       {"session", Json(sessionId)},
                                       {"name", Json(type)},
                                       {"payload", payload}}));
    };
    callbacks.effect = [&context, &session, &sessionId, &taskId, &ordinal](
                           const std::string &kind, const Json &effectArgs,
                           const std::string &cls) -> Json {
        (void)cls;
        const std::string key = kernel::effectKey(taskId, "run", ordinal++);
        auto performed = performHostEffect(context, session, sessionId, taskId, key, kind,
                                           effectArgs, context.pool, {});
        if (performed.ok) {
            return objectOf({{"ok", Json(true)}, {"value", std::move(performed.value)}});
        }
        return objectOf({{"ok", Json(false)}, {"error", Json(performed.error)}});
    };
    auto step = context.pool->runStep(request, callbacks);
    if (!step) {
        return std::unexpected(
            Error{"command_failed", step.error().code + ": " + step.error().message});
    }
    if (!step->draftOps.empty()) {
        auto committed = session.commit(step->draftOps);
        if (!committed) return std::unexpected(committed.error());
        emitAfterCommit(context, sessionId, session.state());
    }
    Json response = objectOf({{"ok", Json(true)}});
    if (const Json *result = step->outcome.find("result"); result != nullptr && !result->isNull()) {
        response.asObject().emplace("result", *result);
    }
    return response;
}

bool isSessionTerminal(const kernel::SessionStore &store, std::string_view sessionId) {
    return isSessionTerminalStore(store, std::string(sessionId));
}

bool notifySubagentParents(HostCommandContext &context, kernel::SessionStore &store) {
    auto ids = store.listSessions();
    if (!ids) return false;
    bool progressed = false;
    for (const auto &childId : *ids) {
        auto child = store.openReadOnly(childId);
        if (!child) continue;
        const auto metaIt = child->state().docs.find("meta");
        if (metaIt == child->state().docs.end() || !metaIt->second.value.isObject()) continue;
        const Json *parentArg = metaIt->second.value.find("parent");
        if (parentArg == nullptr || !parentArg->isString() || parentArg->asString().empty()) {
            continue;
        }
        const std::string parentId = parentArg->asString();
        bool ok = false;
        std::string text;
        if (!isTerminalState(child->state(), &ok, &text)) continue;
        const Json *ownerArg = metaIt->second.value.find("ownerTaskId");
        if (ownerArg == nullptr || !ownerArg->isString()) continue;
        const std::string &ownerTaskId = ownerArg->asString();
        auto parentRo = store.openReadOnly(parentId);
        if (!parentRo) continue;
        const auto ownerIt = parentRo->state().tasks.find(ownerTaskId);
        if (ownerIt == parentRo->state().tasks.end()) continue;
        const Json ownerCheckpoint = ownerIt->second.checkpoint.value_or(Json());
        const Json *mode = ownerCheckpoint.isObject() ? ownerCheckpoint.find("mode") : nullptr;
        if (mode == nullptr || !mode->isString() || mode->asString() != "background") continue;
        if (const auto liveIt = parentRo->state().docs.find("live");
            liveIt != parentRo->state().docs.end() && liveIt->second.value.isObject()) {
            const Json *failure = liveIt->second.value.find("runFailure");
            if (failure != nullptr && failure->isString() && failure->asString() == "aborted") {
                continue;
            }
        }
        const std::string key = "subagent:" + childId;
        if (parentRo->state().signals.contains(key)) continue;
        auto parent = store.openWritable(parentId);
        if (!parent) continue;
        kernel::SignalOp signal;
        signal.key = key;
        signal.name = "subagent";
        signal.version = 1;
        signal.value = objectOf({{"ok", Json(ok)}, {"text", Json(text)}});
        auto committed = parent->commit({Op{signal}});
        if (!committed) continue;
        emitAfterCommit(context, parentId, parent->state());
        context.events->push(objectOf(
            {{"type", Json("event")},
             {"session", Json(parentId)},
             {"name", Json("subagent_finished")},
             {"payload",
              objectOf({{"sessionId", Json(childId)}, {"ok", Json(ok)}, {"text", Json(text)}})}}));
        progressed = true;
    }
    return progressed;
}

PumpResult pumpHostSessions(HostCommandContext &context, kernel::SessionStore &store, Clock &clock,
                            js::JsPool &pool) {
    std::unique_lock<std::mutex> commandLock(context.commandMutex);
    PumpResult pumpResult;
    auto anyProgress = false;
    auto noteWake = [&pumpResult](const std::optional<std::int64_t> &at) {
        if (!at) return;
        if (!pumpResult.nextWakeAt || *at < *pumpResult.nextWakeAt) pumpResult.nextWakeAt = at;
    };
    auto drainPending = [&]() {
        while (!context.pendingCommands.empty()) {
            auto commands = std::move(context.pendingCommands);
            context.pendingCommands.clear();
            for (const auto &cmd : commands) {
                auto targetSession = [&]() {
                    if (!cmd.args.isObject()) return std::string();
                    const Json *session = cmd.args.find("session");
                    if (session == nullptr) session = cmd.args.find("sessionId");
                    return session != nullptr && session->isString() ? session->asString()
                                                                     : std::string();
                }();
                auto dispatched = dispatchHostCommand(context, cmd);
                if (!dispatched) {
                    // 延迟命令在 submit 时已返回 deferred 回执；真正失败转成 error 事件回传。
                    Json::Object errorEvent{{"type", Json("error")},
                                            {"code", Json(dispatched.error().code)},
                                            {"message", Json(dispatched.error().message)},
                                            {"command", Json(cmd.cmd)},
                                            {"commandId", Json(static_cast<std::int64_t>(cmd.id))}};
                    if (!targetSession.empty()) {
                        errorEvent.emplace("session", Json(targetSession));
                    }
                    context.events->push(Json(std::move(errorEvent)));
                }
                if (cmd.cmd == "abort" && !targetSession.empty()) {
                    context.clearAbortCancel(targetSession);
                }
                anyProgress = true;
            }
        }
    };
    drainPending();
    bool hasTaskDefs = false;
    for (const auto &extension : context.registry.extensions()) {
        if (!extension.definition.tasks.empty()) hasTaskDefs = true;
    }
    if (!hasTaskDefs) {
        drainPending();
        pumpResult.progressed = anyProgress;
        return pumpResult;
    }
    auto ids = store.listSessions();
    if (!ids) {
        drainPending();
        pumpResult.progressed = anyProgress;
        return pumpResult;
    }
    for (const auto &sessionId : *ids) {
        if (context.readOnlySessions.contains(sessionId)) continue;
        if (context.abortCancelRequested(sessionId)) continue;
        auto peek = store.openReadOnly(sessionId);
        if (!peek) continue;
        if (const auto metaIt = peek->state().docs.find("meta");
            metaIt != peek->state().docs.end() && metaIt->second.value.isObject()) {
            const Json *archived = metaIt->second.value.find("archived");
            if (archived != nullptr && archived->isBool() && archived->asBool()) continue;
        }
        bool hasActiveTask = false;
        for (const auto &[id, task] : peek->state().tasks) {
            (void)id;
            if (task.status == "pending" || task.status == "running" || task.status == "waiting" ||
                task.status == "sleeping" || task.status == "completing") {
                hasActiveTask = true;
                break;
            }
        }
        noteWake(earliestSleepingUntil(peek->state()));
        if (!hasActiveTask) continue;
        auto pass = runSessionPass(context, sessionId, store, clock, pool, commandLock);
        if (pass.progressed) anyProgress = true;
        noteWake(pass.nextWakeAt);
    }
    if (notifySubagentParents(context, store)) anyProgress = true;
    drainPending();
    pumpResult.progressed = anyProgress;
    return pumpResult;
}

}  // namespace thinking::runtime
