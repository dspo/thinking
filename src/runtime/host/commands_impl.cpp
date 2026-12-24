#include <algorithm>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/ids.h"
#include "kernel/state/doc.h"
#include "kernel/task/abort.h"
#include "kernel/task/scheduler.h"
#include "kernel/view/messages.h"
#include "kernel/view/parent_chain.h"
#include "runtime/host/execution.h"
#include "runtime/host/host_context.h"
#include "runtime/js/registry.h"
#include "thinking/export.h"
#include "thinking/session.h"

namespace thinking::runtime {

namespace {

using kernel::Error;
using kernel::Json;
using kernel::objectOf;

std::string stringArg(const Json &args, std::string_view key, std::string fallback = {}) {
    const Json *value = args.find(key);
    return value && value->isString() ? value->asString() : fallback;
}

bool boolArg(const Json &args, std::string_view key, bool fallback = false) {
    const Json *value = args.find(key);
    return value && value->isBool() ? value->asBool() : fallback;
}

std::string titleOf(const kernel::SessionState &state) {
    const auto it = state.docs.find("meta");
    if (it == state.docs.end()) return "New session";
    const Json *title = it->second.value.find("title");
    return title && title->isString() ? title->asString() : "New session";
}

std::string cwdOf(const kernel::SessionState &state) {
    const auto it = state.docs.find("meta");
    if (it == state.docs.end()) return "";
    const Json *cwd = it->second.value.find("cwd");
    return cwd && cwd->isString() ? cwd->asString() : "";
}

std::string modelOf(const kernel::SessionState &state) {
    const auto it = state.docs.find("agent");
    if (it == state.docs.end()) return "";
    const Json *model = it->second.value.find("model");
    return model && model->isString() ? model->asString() : "";
}

std::expected<Json, Error> createSessionCommand(HostCommandContext &context, const Json &args) {
    std::string sessionId = stringArg(args, "sessionId");
    if (sessionId.empty()) {
        const std::int64_t createdAt = context.clock->nowMs();
        for (int attempt = 0; attempt < 8 && sessionId.empty(); ++attempt) {
            const std::string candidate = kernel::uuidv7(createdAt + attempt);
            std::error_code ec;
            if (!std::filesystem::exists(context.store->sessionPath(candidate), ec)) {
                sessionId = candidate;
            }
        }
    }
    if (sessionId.empty()) return std::unexpected(Error{"io_error", "could not allocate id"});
    const std::int64_t createdAt = context.clock->nowMs();
    const std::string cwd = stringArg(args, "cwd", std::filesystem::current_path().string());
    const std::string title = stringArg(args, "title", "New session");
    const std::string model = stringArg(args, "model");
    const std::string provider = stringArg(args, "provider");
    const std::string accessMode = stringArg(args, "accessMode", "full");
    const std::string approvalMode = stringArg(args, "approvalMode", "auto");
    if (accessMode != "full" && accessMode != "sandbox") {
        return std::unexpected(Error{"invalid_args", "invalid accessMode"});
    }
    if (approvalMode != "auto" && approvalMode != "ask") {
        return std::unexpected(Error{"invalid_args", "invalid approvalMode"});
    }
    std::vector<Json> roots;
    if (const Json *argRoots = args.find("writableRoots"); argRoots && argRoots->isArray()) {
        for (const auto &item : argRoots->asArray()) {
            if (item.isString()) roots.emplace_back(item.asString());
        }
    }
    if (roots.empty()) roots.emplace_back(cwd);
    Json::Array rootsJson;
    for (const auto &root : roots) rootsJson.push_back(root);
    std::optional<kernel::Json> resolvedExtensions;
    if (const Json *extensionsArg = args.find("extensions");
        extensionsArg != nullptr && !extensionsArg->isNull()) {
        auto resolved = context.registry.resolveExtensions(*extensionsArg);
        if (!resolved) return std::unexpected(resolved.error());
        resolvedExtensions = std::move(*resolved);
    }
    auto created = context.store->createSession(sessionId, createdAt);
    if (!created) return std::unexpected(created.error());
    auto session = context.store->openWritable(sessionId);
    if (!session) return std::unexpected(session.error());
    const Json meta = objectOf({{"sessionId", Json(sessionId)},
                                {"title", Json(title)},
                                {"cwd", Json(cwd)},
                                {"writableRoots", Json(std::move(rootsJson))},
                                {"accessMode", Json(accessMode)},
                                {"approvalMode", Json(approvalMode)},
                                {"createdAt", Json(createdAt)}});
    auto metaResult = session->commit({kernel::Op{kernel::DocOp{"meta", 1, meta}}});
    if (!metaResult) return std::unexpected(metaResult.error());
    if (!model.empty() || !provider.empty() || resolvedExtensions) {
        Json::Array extensionList;
        if (resolvedExtensions && resolvedExtensions->isArray()) {
            extensionList = resolvedExtensions->asArray();
        }
        const Json agent = objectOf({{"provider", Json(provider)},
                                     {"model", Json(model)},
                                     {"effort", Json("medium")},
                                     {"extensions", Json(std::move(extensionList))}});
        auto agentResult = session->commit({kernel::Op{kernel::DocOp{"agent", 1, agent}}});
        if (!agentResult) return std::unexpected(agentResult.error());
    }
    return objectOf({{"sessionId", Json(sessionId)}});
}

std::expected<Json, Error> listSessionsCommand(HostCommandContext &context, const Json &args) {
    auto ids = context.store->listSessions();
    if (!ids) return std::unexpected(ids.error());
    const bool includeArchived = boolArg(args, "includeArchived", false);
    Json::Array sessions;
    for (const auto &sessionId : *ids) {
        auto session = context.store->openReadOnly(sessionId);
        if (!session) continue;
        const auto metaIt = session->state().docs.find("meta");
        bool archived = false;
        if (metaIt != session->state().docs.end() && metaIt->second.value.isObject()) {
            const Json *flag = metaIt->second.value.find("archived");
            archived = flag != nullptr && flag->isBool() && flag->asBool();
        }
        if (archived && !includeArchived) continue;
        std::int64_t updatedAt = static_cast<std::int64_t>(session->header().createdAt);
        if (!session->commits().empty()) {
            updatedAt = std::max(updatedAt, session->commits().back().ts);
        }
        Json::Object item{{"sessionId", Json(sessionId)},
                          {"title", Json(titleOf(session->state()))},
                          {"cwd", Json(cwdOf(session->state()))},
                          {"model", Json(modelOf(session->state()))},
                          {"updatedAt", Json(updatedAt)}};
        if (archived) item.emplace("archived", Json(true));
        sessions.emplace_back(std::move(item));
    }
    return objectOf({{"sessions", Json(std::move(sessions))}});
}

std::expected<Json, Error> wakeStateCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = stringArg(args, "session");
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    auto session = context.store->openReadOnly(sessionId);
    if (!session) return std::unexpected(session.error());
    const auto wake = kernel::wakeState(session->state());
    return objectOf(
        {{"active", Json(wake.active)}, {"at", wake.at ? Json(*wake.at) : Json(nullptr)}});
}

std::string sessionArg(const Json &args) {
    std::string session = stringArg(args, "session");
    if (session.empty()) return stringArg(args, "sessionId");
    return session;
}

std::expected<kernel::Session, Error> openViewSession(HostCommandContext &context,
                                                      const std::string &sessionId,
                                                      const Json &args) {
    if (boolArg(args, "readOnly")) context.readOnlySessions.insert(sessionId);
    return context.store->openReadOnly(sessionId);
}

std::expected<Json, Error> openViewCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    auto session = openViewSession(context, sessionId, args);
    if (!session) return std::unexpected(session.error());
    auto effective = kernel::composeEffectiveState(*context.store, sessionId, session->state());
    if (!effective) return std::unexpected(effective.error());
    const kernel::SessionState &viewState =
        effective->has_value() ? (*effective).value() : session->state();
    kernel::ViewWindow window;
    if (const Json *win = args.find("window"); win && win->isObject()) {
        if (const Json *mx = win->find("max"); mx && mx->isInt()) {
            window.max = static_cast<int>(mx->asInt());
        }
        if (const Json *mn = win->find("min"); mn && mn->isInt()) {
            window.min = static_cast<int>(mn->asInt());
        }
    }
    std::optional<std::uint64_t> cursor;
    if (const Json *cur = args.find("cursor"); cur && cur->isInt() && cur->asInt() >= 0) {
        cursor = static_cast<std::uint64_t>(cur->asInt());
    }
    auto managerIt = context.views.find(sessionId);
    if (managerIt == context.views.end()) {
        managerIt = context.views.try_emplace(sessionId, sessionId).first;
    }
    auto result = managerIt->second.openView(viewState, cursor, window);
    if (!result) return std::unexpected(result.error());
    context.viewSession[result->viewId] = sessionId;
    return kernel::openViewToJson(*result);
}

std::string viewSessionId(const HostCommandContext &context, const Json &args) {
    const std::string viewId = stringArg(args, "view");
    const auto it = context.viewSession.find(viewId);
    return it == context.viewSession.end() ? "" : it->second;
}

std::expected<Json, Error> loadEarlierCommand(HostCommandContext &context, const Json &args) {
    const std::string viewId = stringArg(args, "view");
    const std::string sessionId = viewSessionId(context, args);
    if (sessionId.empty()) return std::unexpected(Error{"view_not_found", "unknown view"});
    auto session = context.store->openReadOnly(sessionId);
    if (!session) return std::unexpected(session.error());
    auto effective = kernel::composeEffectiveState(*context.store, sessionId, session->state());
    if (!effective) return std::unexpected(effective.error());
    const kernel::SessionState &viewState =
        effective->has_value() ? (*effective).value() : session->state();
    int count = 50;
    if (const Json *c = args.find("count"); c && c->isInt() && c->asInt() > 0) {
        count = static_cast<int>(c->asInt());
    }
    auto result = context.views.at(sessionId).loadEarlier(viewId, viewState,
                                                          stringArg(args, "before"), count);
    if (!result) return std::unexpected(result.error());
    return kernel::loadEarlierToJson(*result);
}

std::expected<Json, Error> fillGapCommand(HostCommandContext &context, const Json &args) {
    const std::string viewId = stringArg(args, "view");
    const std::string sessionId = viewSessionId(context, args);
    if (sessionId.empty()) return std::unexpected(Error{"view_not_found", "unknown view"});
    auto session = context.store->openReadOnly(sessionId);
    if (!session) return std::unexpected(session.error());
    auto effective = kernel::composeEffectiveState(*context.store, sessionId, session->state());
    if (!effective) return std::unexpected(effective.error());
    const kernel::SessionState &viewState =
        effective->has_value() ? (*effective).value() : session->state();
    const Json *from = args.find("fromSeq");
    const Json *to = args.find("toSeq");
    if (!from || !from->isInt() || !to || !to->isInt()) {
        return std::unexpected(Error{"invalid_args", "fromSeq/toSeq required"});
    }
    auto result = context.views.at(sessionId).fillGap(viewId, viewState,
                                                      static_cast<std::uint64_t>(from->asInt()),
                                                      static_cast<std::uint64_t>(to->asInt()));
    if (!result) return std::unexpected(result.error());
    return kernel::fillGapToJson(*result);
}

std::expected<Json, Error> resumeCommand(HostCommandContext &context, const Json &args) {
    const std::string viewId = stringArg(args, "view");
    const std::string sessionId = viewSessionId(context, args);
    if (sessionId.empty()) return std::unexpected(Error{"view_not_found", "unknown view"});
    auto session = context.store->openReadOnly(sessionId);
    if (!session) return std::unexpected(session.error());
    auto effective = kernel::composeEffectiveState(*context.store, sessionId, session->state());
    if (!effective) return std::unexpected(effective.error());
    const kernel::SessionState &viewState =
        effective->has_value() ? (*effective).value() : session->state();
    std::uint64_t cursor = 0;
    if (const Json *cur = args.find("cursor"); cur && cur->isInt() && cur->asInt() >= 0) {
        cursor = static_cast<std::uint64_t>(cur->asInt());
    }
    std::set<std::string> seen;
    if (const Json *seenArg = args.find("seen")) {
        if (seenArg->isArray()) {
            for (const auto &item : seenArg->asArray()) {
                if (item.isString()) seen.insert(item.asString());
            }
        } else if (seenArg->isObject()) {
            for (const auto &[key, value] : seenArg->asObject()) {
                (void)value;
                seen.insert(key);
            }
        }
    }
    auto result = context.views.at(sessionId).resume(
        viewId, viewState, cursor,
        seen.empty() ? std::nullopt : std::optional<std::set<std::string>>(seen));
    if (!result) return std::unexpected(result.error());
    return kernel::openViewToJson(*result);
}

std::expected<Json, Error> closeViewCommand(HostCommandContext &context, const Json &args) {
    const std::string viewId = stringArg(args, "view");
    const std::string sessionId = viewSessionId(context, args);
    if (sessionId.empty()) return std::unexpected(Error{"view_not_found", "unknown view"});
    auto closed = context.views.at(sessionId).closeView(viewId);
    if (!closed) return std::unexpected(closed.error());
    context.viewSession.erase(viewId);
    return objectOf({{"ok", Json(true)}});
}

std::expected<kernel::Session, Error> openWritable(HostCommandContext &context,
                                                   const std::string &sessionId) {
    if (context.readOnlySessions.contains(sessionId)) {
        return std::unexpected(Error{"read_only", "session opened read-only"});
    }
    return context.store->openWritable(sessionId);
}

std::expected<Json, Error> sendInputCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    const std::string text = stringArg(args, "text");
    if (text.empty()) return std::unexpected(Error{"invalid_args", "text required"});
    const std::string mode = stringArg(args, "mode", "prompt");
    if (mode != "prompt" && mode != "steer" && mode != "follow_up") {
        return std::unexpected(Error{"invalid_args", "invalid mode"});
    }
    auto session = openWritable(context, sessionId);
    if (!session) return std::unexpected(session.error());
    Json::Array inbox;
    if (const auto it = session->state().docs.find("inbox");
        it != session->state().docs.end() && it->second.value.isArray()) {
        inbox = it->second.value.asArray();
    }
    const std::int64_t seq = static_cast<std::int64_t>(session->state().seq + 1);
    const std::string inboxId = "inbox-" + std::to_string(seq) + "-" + std::to_string(inbox.size());
    Json::Object item{{"id", Json(inboxId)},
                      {"kind", Json(mode)},
                      {"content", Json(text)},
                      {"seq", Json(seq)},
                      {"state", Json("queued")}};
    if (const Json *quotes = args.find("quotes"); quotes && quotes->isArray()) {
        item.emplace("quotes", *quotes);
    }
    inbox.emplace_back(std::move(item));
    auto committed =
        session->commit({kernel::Op{kernel::DocOp{"inbox", 1, Json(std::move(inbox))}}});
    if (!committed) return std::unexpected(committed.error());
    emitAfterCommit(context, sessionId, session->state());
    if (context.registry.findTask("generation", "0.1.0") == nullptr) {
        return std::unexpected(
            Error{"no_generation_extension", "sendInput queued but generation extension missing"});
    }
    bool activeGeneration = false;
    for (const auto &[id, task] : session->state().tasks) {
        (void)id;
        if (task.name == "generation" && task.status != "done" && task.status != "failed") {
            activeGeneration = true;
            break;
        }
    }
    if (!activeGeneration) {
        kernel::TaskOp create;
        create.type = "create";
        create.id = kernel::taskId(session->state().seq + 1, 0);
        create.name = "generation";
        create.version = "0.1.0";
        create.phase = "prepare";
        auto created = session->commit({kernel::Op{create}});
        if (!created) return std::unexpected(created.error());
        emitAfterCommit(context, sessionId, session->state());
    }
    return objectOf({{"queued", Json(true)}, {"inboxId", Json(inboxId)}});
}

std::expected<Json, Error> approvalCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    const std::string key = stringArg(args, "key");
    const std::string decision = stringArg(args, "decision");
    if (key.empty() || (decision != "allow" && decision != "deny")) {
        return std::unexpected(Error{"invalid_args", "key/decision invalid"});
    }
    auto session = openWritable(context, sessionId);
    if (!session) return std::unexpected(session.error());
    Json::Object approvals;
    if (const auto it = session->state().docs.find("approvals");
        it != session->state().docs.end() && it->second.value.isObject()) {
        approvals = it->second.value.asObject();
    }
    if (approvals.contains(key)) return objectOf({{"ok", Json(true)}});
    approvals.emplace(key, objectOf({{"decision", Json(decision)},
                                     {"by", Json("user")},
                                     {"at", Json(context.clock->nowMs())}}));
    kernel::SignalOp signal;
    signal.key = key;
    signal.name = "approval";
    signal.version = 1;
    signal.value = objectOf({{"decision", Json(decision)}});
    kernel::EntryOp eventEntry;
    eventEntry.kind = "custom";
    eventEntry.body =
        objectOf({{"customType", Json("event:approval_resolved")},
                  {"data", objectOf({{"key", Json(key)}, {"decision", Json(decision)}})}});
    auto committed =
        session->commit({kernel::Op{kernel::DocOp{"approvals", 1, Json(std::move(approvals))}},
                         kernel::Op{signal}, kernel::Op{eventEntry}});
    if (!committed) return std::unexpected(committed.error());
    emitAfterCommit(context, sessionId, session->state());
    return objectOf({{"ok", Json(true)}});
}

std::expected<void, Error> abortSessionTree(HostCommandContext &context,
                                            const std::string &sessionId,
                                            std::set<std::string> &visited) {
    if (!visited.insert(sessionId).second) return {};
    std::vector<std::string> children;
    if (auto ids = context.store->listSessions()) {
        for (const auto &candidate : *ids) {
            if (candidate == sessionId) continue;
            auto ro = context.store->openReadOnly(candidate);
            if (!ro) continue;
            const auto metaIt = ro->state().docs.find("meta");
            if (metaIt == ro->state().docs.end() || !metaIt->second.value.isObject()) continue;
            const Json *parent = metaIt->second.value.find("parent");
            if (parent != nullptr && parent->isString() && parent->asString() == sessionId) {
                children.push_back(candidate);
            }
        }
    }
    for (const auto &child : children) {
        auto aborted = abortSessionTree(context, child, visited);
        if (!aborted) return std::unexpected(aborted.error());
    }
    {
        auto session = context.store->openWritable(sessionId);
        if (!session) return std::unexpected(session.error());
        auto &state = session->mutableState();
        std::vector<std::string> roots;
        for (const auto &[id, task] : state.tasks) {
            if (!task.owner && task.status != "done" && task.status != "failed") {
                roots.push_back(id);
            }
        }
        for (const auto &rootId : roots) {
            kernel::AbortCoordinator coordinator(
                &state,
                [&session](std::vector<kernel::Op> ops) -> std::expected<void, Error> {
                    auto committed = session->commit(std::move(ops));
                    if (!committed) return std::unexpected(committed.error());
                    return {};
                },
                [](std::string_view, int, std::function<void()> settled) { settled(); },
                [&context](std::string_view childId) {
                    return isSessionTerminal(*context.store, childId);
                });
            auto aborted = coordinator.requestAbort(rootId);
            if (!aborted) return std::unexpected(aborted.error());
        }
        if (!roots.empty()) {
            Json live = Json::object();
            if (const auto liveIt = session->state().docs.find("live");
                liveIt != session->state().docs.end() && liveIt->second.value.isObject()) {
                live = liveIt->second.value;
            }
            if (live.isObject()) {
                auto &liveObj = live.asObject();
                liveObj.insert_or_assign("status", Json("idle"));
                liveObj.insert_or_assign("runId", Json(nullptr));
                liveObj.insert_or_assign("runFailure", Json("aborted"));
                liveObj.erase("pendingGate");
                if (const Json *tools = live.find("tools"); tools != nullptr && tools->isArray()) {
                    Json::Array updated;
                    for (const auto &tool : tools->asArray()) {
                        if (tool.isObject()) {
                            Json copy = tool;
                            const Json *status = copy.find("status");
                            if (status != nullptr && status->isString() &&
                                status->asString() != "done" && status->asString() != "error") {
                                copy.asObject().insert_or_assign("status", Json("error"));
                            }
                            updated.push_back(std::move(copy));
                        } else {
                            updated.push_back(tool);
                        }
                    }
                    live.asObject().insert_or_assign("tools", Json(std::move(updated)));
                }
                auto liveCommitted =
                    session->commit({kernel::Op{kernel::DocOp{"live", 1, std::move(live)}}});
                if (!liveCommitted) return std::unexpected(liveCommitted.error());
            }
        }
        emitAfterCommit(context, sessionId, session->state());
    }
    return {};
}

std::expected<Json, Error> abortCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    std::set<std::string> visited;
    auto aborted = abortSessionTree(context, sessionId, visited);
    if (!aborted) return std::unexpected(aborted.error());
    return objectOf({{"aborted", Json(true)}});
}

std::expected<Json, Error> setModelCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    auto session = openWritable(context, sessionId);
    if (!session) return std::unexpected(session.error());
    Json::Object agent;
    if (const auto it = session->state().docs.find("agent");
        it != session->state().docs.end() && it->second.value.isObject()) {
        agent = it->second.value.asObject();
    }
    if (const Json *model = args.find("model"); model && model->isString()) {
        agent.insert_or_assign("model", *model);
    }
    if (const Json *provider = args.find("provider"); provider && provider->isString()) {
        agent.insert_or_assign("provider", *provider);
    }
    if (!agent.contains("effort")) agent.emplace("effort", Json("medium"));
    if (!agent.contains("extensions")) agent.emplace("extensions", Json::array());
    auto committed =
        session->commit({kernel::Op{kernel::DocOp{"agent", 1, Json(std::move(agent))}}});
    if (!committed) return std::unexpected(committed.error());
    emitAfterCommit(context, sessionId, session->state());
    return objectOf({{"ok", Json(true)}});
}

std::expected<Json, Error> setEffortCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    const std::string effort = stringArg(args, "effort");
    if (sessionId.empty() || effort.empty()) {
        return std::unexpected(Error{"invalid_args", "session/effort required"});
    }
    if (effort != "off" && effort != "low" && effort != "medium" && effort != "high" &&
        effort != "max") {
        return std::unexpected(Error{"invalid_args", "invalid effort"});
    }
    auto session = openWritable(context, sessionId);
    if (!session) return std::unexpected(session.error());
    Json::Object agent;
    if (const auto it = session->state().docs.find("agent");
        it != session->state().docs.end() && it->second.value.isObject()) {
        agent = it->second.value.asObject();
    }
    agent.insert_or_assign("effort", Json(effort));
    if (!agent.contains("provider")) agent.emplace("provider", Json(""));
    if (!agent.contains("model")) agent.emplace("model", Json(""));
    if (!agent.contains("extensions")) agent.emplace("extensions", Json::array());
    auto committed =
        session->commit({kernel::Op{kernel::DocOp{"agent", 1, Json(std::move(agent))}}});
    if (!committed) return std::unexpected(committed.error());
    emitAfterCommit(context, sessionId, session->state());
    return objectOf({{"ok", Json(true)}});
}

std::expected<Json, Error> setAccessCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    auto session = openWritable(context, sessionId);
    if (!session) return std::unexpected(session.error());
    Json::Object meta;
    if (const auto it = session->state().docs.find("meta");
        it != session->state().docs.end() && it->second.value.isObject()) {
        meta = it->second.value.asObject();
    }
    if (const Json *access = args.find("accessMode"); access && access->isString()) {
        if (access->asString() != "full" && access->asString() != "sandbox") {
            return std::unexpected(Error{"invalid_args", "invalid accessMode"});
        }
        meta.insert_or_assign("accessMode", *access);
    }
    if (const Json *approval = args.find("approvalMode"); approval && approval->isString()) {
        if (approval->asString() != "auto" && approval->asString() != "ask") {
            return std::unexpected(Error{"invalid_args", "invalid approvalMode"});
        }
        meta.insert_or_assign("approvalMode", *approval);
    }
    if (const Json *roots = args.find("writableRoots"); roots && roots->isArray()) {
        meta.insert_or_assign("writableRoots", *roots);
    }
    auto committed = session->commit({kernel::Op{kernel::DocOp{"meta", 1, Json(std::move(meta))}}});
    if (!committed) return std::unexpected(committed.error());
    emitAfterCommit(context, sessionId, session->state());
    return objectOf({{"ok", Json(true)}});
}

std::expected<Json, Error> renameCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    const std::string title = stringArg(args, "title");
    if (sessionId.empty() || title.empty()) {
        return std::unexpected(Error{"invalid_args", "session/title required"});
    }
    auto session = openWritable(context, sessionId);
    if (!session) return std::unexpected(session.error());
    Json::Object meta;
    if (const auto it = session->state().docs.find("meta");
        it != session->state().docs.end() && it->second.value.isObject()) {
        meta = it->second.value.asObject();
    }
    meta.insert_or_assign("title", Json(title));
    auto committed = session->commit({kernel::Op{kernel::DocOp{"meta", 1, Json(std::move(meta))}}});
    if (!committed) return std::unexpected(committed.error());
    emitAfterCommit(context, sessionId, session->state());
    return objectOf({{"ok", Json(true)}});
}

std::expected<Json, Error> exportCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    const std::string formatArg = stringArg(args, "format", "markdown");
    ExportFormat format = ExportFormat::Markdown;
    if (formatArg == "markdown" || formatArg == "md") {
        format = ExportFormat::Markdown;
    } else if (formatArg == "jsonl") {
        format = ExportFormat::Jsonl;
    } else {
        return std::unexpected(Error{"invalid_args", "invalid export format"});
    }
    // 仅显式导出路径启用降级只读打开（快照损坏时从 entries.log 重建 transcript）。
    auto session = context.store->openReadOnly(sessionId, {}, true);
    if (!session) return std::unexpected(session.error());
    auto effective = kernel::composeEffectiveState(*context.store, sessionId, session->state());
    if (!effective) return std::unexpected(effective.error());
    const kernel::SessionState &viewState =
        effective->has_value() ? (*effective).value() : session->state();
    auto content = exportTranscript(viewState, sessionId, format);
    if (!content) return std::unexpected(content.error());
    return objectOf({{"content", Json(std::move(*content))}});
}

std::expected<Json, Error> forkCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    std::optional<std::string_view> atEntry;
    std::string atEntryStorage;
    if (const Json *at = args.find("atEntryId");
        at != nullptr && at->isString() && !at->asString().empty()) {
        atEntryStorage = at->asString();
        atEntry = atEntryStorage;
    }
    auto forked = thinking::forkSession(*context.store, sessionId, atEntry, context.clock->nowMs());
    if (!forked) return std::unexpected(forked.error());
    return objectOf({{"sessionId", Json(*forked)}});
}

std::expected<Json, Error> archiveCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    {
        auto check = context.store->openReadOnly(sessionId);
        if (!check) return std::unexpected(check.error());
    }
    std::set<std::string> visited;
    auto aborted = abortSessionTree(context, sessionId, visited);
    if (!aborted) return std::unexpected(aborted.error());
    auto session = openWritable(context, sessionId);
    if (!session) return std::unexpected(session.error());
    Json meta = Json::object();
    if (const auto it = session->state().docs.find("meta");
        it != session->state().docs.end() && it->second.value.isObject()) {
        meta = it->second.value;
    }
    meta.asObject().insert_or_assign("archived", Json(true));
    auto committed = session->commit({kernel::Op{kernel::DocOp{"meta", 1, std::move(meta)}}});
    if (!committed) return std::unexpected(committed.error());
    emitAfterCommit(context, sessionId, session->state());
    return objectOf({{"ok", Json(true)}});
}

std::expected<Json, Error> compactCommand(HostCommandContext &context, const Json &args) {
    const std::string sessionId = sessionArg(args);
    if (sessionId.empty()) return std::unexpected(Error{"invalid_args", "session required"});
    auto session = openWritable(context, sessionId);
    if (!session) return std::unexpected(session.error());
    const std::uint64_t seq = session->state().seq + 1;
    kernel::TaskOp create;
    create.type = "create";
    create.id = kernel::taskId(seq, 0);
    create.name = "compact";
    create.version = "0.1.0";
    create.phase = "run";
    auto committed = session->commit({kernel::Op{create}});
    if (!committed) return std::unexpected(committed.error());
    emitAfterCommit(context, sessionId, session->state());
    return objectOf({{"taskId", Json(create.id)}});
}

}  // namespace

std::expected<Json, Error> applyRegistryCommand(HostCommandContext &context, const Json &args) {
    const std::string extensionsDir = stringArg(args, "extensionsDir", context.extensionsDir);
    const std::string builtinsBundlePath =
        stringArg(args, "builtinsBundlePath", context.builtinsBundlePath);
    runtime::RegistryLoadOptions loadOptions;
    loadOptions.extensionsDir = extensionsDir;
    loadOptions.builtinsBundlePath = builtinsBundlePath;
    auto loaded = runtime::loadRegistry(loadOptions);
    if (!loaded) return std::unexpected(loaded.error());
    context.registry = std::move(*loaded);
    kernel::DocCatalog docs;
    for (const auto &extension : context.registry.extensions()) {
        for (const auto &document : extension.definition.documents) {
            docs.declare(document.name, document.encoding == "full" ? kernel::DocEncoding::Full
                                                                    : kernel::DocEncoding::Delta);
        }
    }
    if (context.store != nullptr) context.store->setDocCatalog(std::move(docs));
    context.extensionsDir = extensionsDir;
    context.builtinsBundlePath = builtinsBundlePath;
    return objectOf({{"registryHash", Json(context.registry.hash())}});
}

std::expected<Json, Error> dispatchHostCommand(HostCommandContext &context,
                                               const CommandEnvelope &command) {
    const Json &args = command.args;
    if (command.cmd == "createSession") return createSessionCommand(context, args);
    if (command.cmd == "listSessions") return listSessionsCommand(context, args);
    if (command.cmd == "wakeState") return wakeStateCommand(context, args);
    if (command.cmd == "openView") return openViewCommand(context, args);
    if (command.cmd == "loadEarlier") return loadEarlierCommand(context, args);
    if (command.cmd == "fillGap") return fillGapCommand(context, args);
    if (command.cmd == "resume") return resumeCommand(context, args);
    if (command.cmd == "closeView") return closeViewCommand(context, args);
    if (command.cmd == "sendInput") return sendInputCommand(context, args);
    if (command.cmd == "approval") return approvalCommand(context, args);
    if (command.cmd == "abort") return abortCommand(context, args);
    if (command.cmd == "setModel") return setModelCommand(context, args);
    if (command.cmd == "setEffort") return setEffortCommand(context, args);
    if (command.cmd == "setAccess") return setAccessCommand(context, args);
    if (command.cmd == "rename") return renameCommand(context, args);
    if (command.cmd == "compact") return compactCommand(context, args);
    if (command.cmd == "export") return exportCommand(context, args);
    if (command.cmd == "fork") return forkCommand(context, args);
    if (command.cmd == "archive") return archiveCommand(context, args);
    if (command.cmd == "invoke") {
        const std::string sessionId = sessionArg(args);
        std::string commandName = stringArg(args, "command");
        if (commandName.empty()) commandName = stringArg(args, "cmd");
        if (sessionId.empty() || commandName.empty()) {
            return std::unexpected(Error{"invalid_args", "session/command required"});
        }
        if (context.readOnlySessions.contains(sessionId)) {
            return std::unexpected(Error{"read_only", "session opened read-only"});
        }
        Json callArgs = Json::object();
        if (const Json *provided = args.find("args"); provided != nullptr && !provided->isNull()) {
            callArgs = *provided;
        } else if (args.isObject()) {
            Json::Object rest;
            for (const auto &[key, value] : args.asObject()) {
                if (key == "session" || key == "sessionId" || key == "command" || key == "cmd") {
                    continue;
                }
                rest.emplace(key, value);
            }
            callArgs = Json(std::move(rest));
        }
        return invokeExtensionCommand(context, sessionId, commandName, callArgs);
    }
    if (command.cmd == "applyRegistry") return applyRegistryCommand(context, args);
    return std::unexpected(Error{"unknown_command", "unknown command " + command.cmd});
}

}  // namespace thinking::runtime
