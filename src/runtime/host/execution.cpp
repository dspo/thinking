#include "runtime/host/execution.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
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
#include "runtime/effect/fs_provider.h"
#include "runtime/effect/process_provider.h"
#include "runtime/js/registry.h"
#include "runtime/llm/stream.h"
#include "runtime/textfile/hashline.h"

namespace thinking::runtime {

namespace {

using kernel::applyOutcome;
using kernel::EffectCallOptions;
using kernel::EffectExecution;
using kernel::EffectJournal;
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
    Json snapshot = kernel::stateToJson(state);
    if (snapshot.isObject()) {
        snapshot.asObject().emplace("sessionId", Json(sessionId));
        snapshot.asObject().emplace("registry", context.registry.snapshot());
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

std::string taskPhaseScript(const Registry &registry, const std::string &taskName,
                            const std::string &taskVersion, const std::string &phase) {
    std::string script;
    script.append("const __thinkingDefs = [];\n");
    for (const auto &extension : registry.extensions()) {
        script.append("globalThis.__thinkingCapturedDefinition = undefined;\n");
        script.append("(() => {\n");
        script.append(extension.source);
        script.append(
            "\n;const __thinkingOne = (typeof __thinkingExtension !== \"undefined\" && "
            "__thinkingExtension && __thinkingExtension.default) ? "
            "__thinkingExtension.default : globalThis.__thinkingCapturedDefinition;\n");
        script.append("if (__thinkingOne) __thinkingDefs.push(__thinkingOne);\n");
        script.append("})();\n");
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
        "      __tools.push({ name: tool.name, origin: def.name, description: typeof "
        "tool.description === 'string' ? tool.description : '', parameters: tool.parameters || {}, "
        "requires: Array.isArray(tool.requires) ? tool.requires : [], readOnly: tool.readOnly === "
        "true, "
        "requiresApproval: tool.requiresApproval === true, replayClass: replay.class || 'pure' "
        "});\n");
    script.append("    }\n");
    script.append("  }\n");
    script.append("  __tools.sort((a, b) => a.name < b.name ? -1 : a.name > b.name ? 1 : 0);\n");
    script.append("  return __tools;\n");
    script.append("};\n");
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

EffectContext makeEffectContext(const Session &session, const std::string &sessionId,
                                const std::string &taskId) {
    EffectContext effectContext;
    effectContext.sessionId = sessionId;
    effectContext.taskId = taskId;
    effectContext.cwd = "/";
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

void syncTextfileSnapshots(const SessionState &state) {
    auto &store = thinking::edit::SnapshotStore::Instance();
    store.Reset();
    const auto it = state.docs.find("textfile");
    if (it == state.docs.end() || !it->second.value.isObject()) return;
    for (const auto &[path, raw] : it->second.value.asObject()) {
        if (!raw.isObject()) continue;
        auto content = kernel::readWholeFile(path);
        if (!content) continue;
        const Json *provenance = raw.find("provenance");
        const Json *seen = raw.find("seen");
        std::vector<std::size_t> lines;
        if (seen != nullptr && seen->isArray()) {
            for (const auto &item : seen->asArray()) {
                if (item.isInt() && item.asInt() > 0) {
                    lines.push_back(static_cast<std::size_t>(item.asInt()));
                }
            }
        }
        if (provenance != nullptr && provenance->isString() &&
            provenance->asString() == "authored") {
            (void)store.RecordWritten(path, *content);
        } else {
            const std::string tag = store.RecordText(path, *content, lines);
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

EffectExecution performHostEffect(HostCommandContext &context, Session &session,
                                  const std::string &sessionId, const std::string &taskId,
                                  const std::string &kind, const Json &args) {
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
    EffectContext effectContext = makeEffectContext(session, sessionId, taskId);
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
    return EffectExecution{false, Json(), "unsupported_effect: " + kind};
}

struct SessionPassResult {
    bool progressed = false;
};

SessionPassResult runSessionPass(HostCommandContext &context, const std::string &sessionId,
                                 kernel::SessionStore &store, Clock &clock, js::JsPool &pool) {
    SessionPassResult result;
    auto opened = store.openWritable(sessionId);
    if (!opened) return result;
    Session session = std::move(*opened);
    RegistryTaskCatalog catalog(context.registry);
    Scheduler scheduler(
        &session.mutableState(),
        [&session](std::vector<Op> ops) -> std::expected<void, Error> {
            auto committed = session.commit(std::move(ops));
            if (!committed) return std::unexpected(committed.error());
            return {};
        },
        SchedulerOptions{8, sessionId});
    std::uint64_t beforeSeq = session.state().seq;
    auto requests = scheduler.pump(clock.nowMs());
    if (session.state().seq != beforeSeq) {
        result.progressed = true;
        emitAfterCommit(context, sessionId, session.state());
    }
    if (!requests) return result;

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
        if (request.name == "tool") syncTextfileSnapshots(session.state());
        js::JsStepRequest jsRequest;
        jsRequest.taskId = request.taskId;
        jsRequest.sessionId = sessionId;
        jsRequest.phase = request.phase;
        jsRequest.attempt = request.attempt;
        jsRequest.checkpoint = request.checkpoint ? *request.checkpoint : Json(nullptr);
        jsRequest.sessionSnapshot = buildSessionSnapshot(context, sessionId, session.state());
        jsRequest.nowMs = clock.nowMs();
        jsRequest.script =
            taskPhaseScript(context.registry, request.name, request.version, request.phase);
        std::size_t ordinal = 0;
        if (request.checkpoint && request.checkpoint->isObject()) {
            if (const Json *base = request.checkpoint->find("effectBase");
                base != nullptr && base->isInt() && base->asInt() >= 0) {
                ordinal = static_cast<std::size_t>(base->asInt());
            }
        }
        js::JsStepCallbacks callbacks;
        callbacks.effect = [&context, &session, &sessionId, &request, &ordinal](
                               const std::string &kind, const Json &args,
                               const std::string &cls) -> Json {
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
                [&context, &session, &sessionId, &request](
                    const std::string &effectKind, const Json &effectArgs, const std::string &) {
                    return performHostEffect(context, session, sessionId, request.taskId,
                                             effectKind, effectArgs);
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
        auto step = pool.runStep(jsRequest, callbacks);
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
    return result;
}

}  // namespace

bool pumpHostSessions(HostCommandContext &context, kernel::SessionStore &store, Clock &clock,
                      js::JsPool &pool) {
    bool hasTaskDefs = false;
    for (const auto &extension : context.registry.extensions()) {
        if (!extension.definition.tasks.empty()) hasTaskDefs = true;
    }
    if (!hasTaskDefs) return false;
    auto ids = store.listSessions();
    if (!ids) return false;
    bool anyProgress = false;
    for (const auto &sessionId : *ids) {
        if (context.readOnlySessions.contains(sessionId)) continue;
        auto peek = store.openReadOnly(sessionId);
        if (!peek) continue;
        bool hasActiveTask = false;
        for (const auto &[id, task] : peek->state().tasks) {
            (void)id;
            if (task.status == "pending" || task.status == "running" || task.status == "waiting" ||
                task.status == "sleeping" || task.status == "completing") {
                hasActiveTask = true;
                break;
            }
        }
        if (!hasActiveTask) continue;
        auto pass = runSessionPass(context, sessionId, store, clock, pool);
        if (pass.progressed) anyProgress = true;
    }
    return anyProgress;
}

}  // namespace thinking::runtime
