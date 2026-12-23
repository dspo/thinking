#include "thinking/host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>
#include <utility>

#include "kernel/common/ids.h"
#include "kernel/log/open.h"
#include "kernel/state/apply.h"
#include "kernel/task/scheduler.h"
#include "runtime/clock/clock.h"
#include "runtime/host/command.h"
#include "runtime/host/queue.h"

namespace thinking {

using kernel::CommitInfo;
using kernel::DocOp;
using kernel::Error;
using kernel::Json;
using kernel::objectOf;
using kernel::Session;
using kernel::SessionStore;
using kernel::TaskRecord;

struct Host::Impl {
    explicit Impl(const HostOptions &options) : clock(options.clock), store(options.sessionsRoot) {
        runtimeThread = std::thread([this] {
            std::unique_lock<std::mutex> lock(m_wakeMutex);
            m_wakeCv.wait(lock, [this] { return m_stop; });
        });
    }

    ~Impl() { stopThread(); }

    void stopThread() {
        {
            std::scoped_lock lock(m_wakeMutex);
            m_stop = true;
        }
        m_wakeCv.notify_all();
        if (runtimeThread.joinable()) runtimeThread.join();
    }

    runtime::Clock clock;
    SessionStore store;
    runtime::EventQueue events;
    std::mutex commandMutex;
    std::atomic<bool> shuttingDown{false};
    std::mutex m_wakeMutex;
    std::condition_variable m_wakeCv;
    bool m_stop = false;
    std::thread runtimeThread;
};

namespace {

bool isKnownCommand(std::string_view cmd) {
    constexpr std::string_view kCommands[] = {
        "createSession", "openView",  "loadEarlier", "fillGap",  "resume",    "closeView",
        "sendInput",     "abort",     "approval",    "setModel", "setEffort", "setAccess",
        "compact",       "invoke",    "fork",        "export",   "rename",    "listSessions",
        "applyRegistry", "wakeState", "shutdown",
    };
    return std::ranges::any_of(kCommands,
                               [cmd](std::string_view cmdName) { return cmdName == cmd; });
}

std::string stringArg(const Json &args, std::string_view key, std::string fallback) {
    const Json *value = args.find(key);
    if (value && value->isString()) return value->asString();
    return fallback;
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

std::expected<void, Error> createSessionImpl(SessionStore &store, const Json &args,
                                             const runtime::Clock &clock, Json *result) {
    std::string sessionId = stringArg(args, "sessionId", "");
    if (sessionId.empty()) {
        const std::int64_t createdAt = clock.nowMs();
        for (int attempt = 0; attempt < 8 && sessionId.empty(); ++attempt) {
            const std::string candidate = kernel::uuidv7(createdAt + attempt);
            std::error_code ec;
            if (!std::filesystem::exists(store.sessionPath(candidate), ec)) sessionId = candidate;
        }
    }
    if (sessionId.empty()) {
        return std::unexpected(Error{"io_error", "could not allocate session id"});
    }
    const std::int64_t createdAt = clock.nowMs();
    const std::string cwd = stringArg(args, "cwd", std::filesystem::current_path().string());
    const std::string title = stringArg(args, "title", "New session");
    const std::string model = stringArg(args, "model", "");
    const std::string provider = stringArg(args, "provider", "");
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

    auto created = store.createSession(sessionId, createdAt);
    if (!created) return std::unexpected(created.error());
    auto session = Session::openWritable(store.sessionPath(sessionId));
    if (!session) return std::unexpected(session.error());
    const Json meta = objectOf({{"sessionId", Json(sessionId)},
                                {"title", Json(title)},
                                {"cwd", Json(cwd)},
                                {"writableRoots", Json(std::move(rootsJson))},
                                {"accessMode", Json(accessMode)},
                                {"approvalMode", Json(approvalMode)},
                                {"createdAt", Json(createdAt)}});
    auto metaResult = session->commit({kernel::Op{DocOp{"meta", 1, meta}}});
    if (!metaResult) return std::unexpected(metaResult.error());
    if (!model.empty() || !provider.empty()) {
        const Json agent = objectOf({{"provider", Json(provider)},
                                     {"model", Json(model)},
                                     {"effort", Json("medium")},
                                     {"extensions", Json::array()}});
        auto agentResult = session->commit({kernel::Op{DocOp{"agent", 1, agent}}});
        if (!agentResult) return std::unexpected(agentResult.error());
    }
    *result = objectOf({{"sessionId", Json(sessionId)}});
    return {};
}

std::expected<Json, Error> listSessionsImpl(SessionStore &store) {
    auto ids = store.listSessions();
    if (!ids) return std::unexpected(ids.error());
    Json::Array sessions;
    for (const auto &sessionId : *ids) {
        auto session = store.openReadOnly(sessionId);
        if (!session) continue;
        Json::Object item{
            {"sessionId", Json(sessionId)},
            {"title", Json(titleOf(session->state()))},
            {"cwd", Json(cwdOf(session->state()))},
            {"model", Json(modelOf(session->state()))},
            {"updatedAt", Json(static_cast<std::int64_t>(session->header().createdAt))}};
        const auto metaIt = session->state().docs.find("meta");
        if (metaIt != session->state().docs.end()) {
            const Json *archived = metaIt->second.value.find("archived");
            if (archived && archived->isBool() && archived->asBool()) {
                item.emplace("archived", Json(true));
            }
        }
        sessions.emplace_back(std::move(item));
    }
    return objectOf({{"sessions", Json(std::move(sessions))}});
}

}  // namespace

Host::Host(HostOptions options) : m_options(std::move(options)) {}

Host::~Host() {
    if (m_impl) {
        m_impl->shuttingDown.store(true);
        m_impl->events.close();
        m_impl->stopThread();
    }
}

std::expected<std::unique_ptr<Host>, Error> Host::create(HostOptions options) {
    if (options.sessionsRoot.empty()) {
        return std::unexpected(Error{"invalid_options", "sessionsRoot required"});
    }
    if (options.maxParallel <= 0) options.maxParallel = 8;
    if (options.runtimeThreads <= 0) options.runtimeThreads = 1;
    std::error_code ec;
    std::filesystem::create_directories(options.sessionsRoot, ec);
    if (ec) {
        return std::unexpected(Error{"io_error", "create sessionsRoot: " + ec.message()});
    }
    auto host = std::make_unique<Host>(std::move(options));
    host->m_impl = std::make_unique<Impl>(host->m_options);
    return host;
}

std::int64_t Host::nowMs() const { return m_impl ? m_impl->clock.nowMs() : kernel::systemNowMs(); }

void Host::pushEvent(Json event) {
    if (m_impl) m_impl->events.push(std::move(event));
}

std::expected<Json, Error> Host::wakeState(std::string_view sessionId) {
    if (!m_impl) return std::unexpected(Error{"invalid_state", "host not initialized"});
    auto session = m_impl->store.openReadOnly(sessionId);
    if (!session) return std::unexpected(session.error());
    const auto wake = kernel::wakeState(session->state());
    return objectOf(
        {{"active", Json(wake.active)}, {"at", wake.at ? Json(*wake.at) : Json(nullptr)}});
}

std::expected<Json, Error> Host::submit(const CommandEnvelope &command) {
    if (!m_impl) return std::unexpected(Error{"invalid_state", "host not initialized"});
    if (m_impl->shuttingDown.load()) {
        return std::unexpected(Error{"shutting_down", "host is shutting down"});
    }
    std::scoped_lock lock(m_impl->commandMutex);
    if (m_impl->shuttingDown.load()) {
        return std::unexpected(Error{"shutting_down", "host is shutting down"});
    }
    if (command.cmd == "createSession") {
        Json result;
        auto created = createSessionImpl(m_impl->store, command.args, m_impl->clock, &result);
        if (!created) return std::unexpected(created.error());
        return result;
    }
    if (command.cmd == "listSessions") {
        return listSessionsImpl(m_impl->store);
    }
    if (command.cmd == "wakeState") {
        const std::string sessionId = stringArg(command.args, "session", "");
        if (sessionId.empty()) {
            return std::unexpected(Error{"invalid_args", "session required"});
        }
        return wakeState(sessionId);
    }
    if (command.cmd == "shutdown") {
        m_impl->shuttingDown.store(true);
        m_impl->events.close();
        m_impl->stopThread();
        return objectOf({{"ok", Json(true)}});
    }
    if (isKnownCommand(command.cmd)) {
        return std::unexpected(Error{"not_implemented", "command not implemented yet"});
    }
    return std::unexpected(Error{"unknown_command", "unknown command " + command.cmd});
}

std::expected<std::vector<Json>, Error> Host::poll(int maxEvents, int waitMs) {
    if (!m_impl) return std::unexpected(Error{"invalid_state", "host not initialized"});
    if (maxEvents <= 0) return std::vector<Json>{};
    waitMs = std::max(waitMs, 0);
    return m_impl->events.pop(maxEvents, waitMs);
}

std::expected<void, Error> Host::shutdown() {
    if (!m_impl) return {};
    if (m_impl->shuttingDown.exchange(true)) {
        return {};
    }
    m_impl->events.close();
    m_impl->stopThread();
    return {};
}

}  // namespace thinking
