#include "backend.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#if !defined(_WIN32)
#include <pthread.h>
#endif

#include "instance_lock.h"
#include "thinking/host.h"

namespace thinking::tui {

namespace {

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;

std::vector<Json> extractEntries(const Json &result) {
    std::vector<Json> out;
    const Json *entries = field(result, "entries");
    if (entries == nullptr || !entries->isArray()) return out;
    for (const auto &entry : entries->asArray()) out.push_back(entry);
    return out;
}

std::vector<Json> extractTasks(const Json &result) {
    std::vector<Json> out;
    const Json *tasks = field(result, "tasks");
    if (tasks == nullptr || !tasks->isArray()) return out;
    for (const auto &task : tasks->asArray()) out.push_back(task);
    return out;
}

void mergeTasks(std::vector<Json> &target, const Json &tasks) {
    if (!tasks.isArray()) return;
    for (const auto &task : tasks.asArray()) {
        const std::string id = stringField(task, "id");
        if (id.empty()) continue;
        bool replaced = false;
        for (auto &existing : target) {
            if (stringField(existing, "id") == id) {
                existing = task;
                replaced = true;
                break;
            }
        }
        if (!replaced) target.push_back(task);
    }
}

void removeDropped(std::vector<Json> &entries, const Json &dropped) {
    if (!dropped.isArray()) return;
    for (const auto &item : dropped.asArray()) {
        if (!item.isString()) continue;
        const std::string &id = item.asString();
        std::erase_if(entries, [&id](const Json &entry) { return stringField(entry, "id") == id; });
    }
}

void appendOrReplaceEntries(std::vector<Json> &entries, const Json &incoming) {
    if (!incoming.isArray()) return;
    for (const auto &entry : incoming.asArray()) {
        const std::string id = stringField(entry, "id");
        if (id.empty()) continue;
        bool replaced = false;
        for (auto &existing : entries) {
            if (stringField(existing, "id") == id) {
                existing = entry;
                replaced = true;
                break;
            }
        }
        if (!replaced) entries.push_back(entry);
    }
}

std::string eventSummary(const Json &event) {
    std::string type = stringField(event, "type", "?");
    if (type == "view.commit") {
        return "view.commit seq=" + std::to_string(intField(event, "seq", 0));
    }
    if (type == "live.patch") {
        return "live.patch run=" + stringField(event, "runId") +
               " seq=" + std::to_string(intField(event, "seq", 0));
    }
    if (type == "live.close") {
        return "live.close run=" + stringField(event, "runId");
    }
    if (type == "wake") {
        return "wake active=" + std::string(boolField(event, "active") ? "true" : "false");
    }
    if (type == "task.changed") {
        const Json *task = field(event, "task");
        return "task.changed " +
               (task != nullptr ? stringField(*task, "id") + " " + stringField(*task, "status")
                                : std::string());
    }
    if (type == "event") {
        return "event " + stringField(event, "name");
    }
    if (type == "error") {
        return "error " + stringField(event, "code") + ": " + stringField(event, "message");
    }
    return type;
}

}  // namespace

struct TuiBackend::Impl {
    struct AsyncTask {
        std::string command;
        Json args;
    };

    std::unique_ptr<InstanceLock> lock;
    std::unique_ptr<Host> host;
    std::atomic<std::uint32_t> next_command_id{1};
    TuiLaunchOptions options;

    std::mutex worker_mutex;
    std::condition_variable worker_cv;
    std::deque<AsyncTask> queue;
    bool worker_stop = false;
    std::thread worker;
#if !defined(_WIN32)
    pthread_t worker_pthread{};
    bool worker_pthread_active = false;
#endif
    std::string active_session;
    std::string active_inner_command;

    std::mutex cancel_mutex;
    std::vector<std::thread> cancel_threads;

    std::mutex local_mutex;
    std::vector<Json> local_events;

    std::optional<Json> submit(const std::string &command, Json args, std::string *error) {
        if (host == nullptr) {
            if (error != nullptr) *error = "host not started";
            return std::nullopt;
        }
        CommandEnvelope envelope;
        envelope.id = next_command_id.fetch_add(1);
        envelope.cmd = command;
        envelope.args = std::move(args);
        auto result = host->submit(envelope);
        if (!result) {
            if (error != nullptr) *error = result.error().code + ": " + result.error().message;
            return std::nullopt;
        }
        return *result;
    }

    void pushLocalError(const std::string &sessionId, const std::string &message) {
        Json::Object event{{"type", Json("error")},
                           {"code", Json("command_failed")},
                           {"message", Json(message)},
                           {"command", Json("invoke")}};
        if (!sessionId.empty()) event.emplace("session", Json(sessionId));
        std::scoped_lock guard(local_mutex);
        local_events.emplace_back(std::move(event));
    }

    void spawnCancel(const std::string &sessionId) {
        if (sessionId.empty() || host == nullptr) return;
        std::scoped_lock guard(cancel_mutex);
        cancel_threads.emplace_back([this, sessionId] {
            if (host == nullptr) return;
            CommandEnvelope envelope;
            envelope.id = next_command_id.fetch_add(1);
            envelope.cmd = "abort";
            envelope.args = thinking::kernel::objectOf({{"session", Json(sessionId)}});
            const auto aborted = host->submit(envelope);
            (void)aborted;
        });
    }

    static std::string innerCommandFrom(const Json &args) {
        std::string command = stringField(args, "command");
        if (command.empty()) command = stringField(args, "cmd");
        return command;
    }

    void workerLoop() {
        for (;;) {
            AsyncTask task;
            {
                std::unique_lock guard(worker_mutex);
                worker_cv.wait(guard, [this] { return worker_stop || !queue.empty(); });
                if (worker_stop) break;
                task = std::move(queue.front());
                queue.pop_front();
                active_session = sessionFrom(task.args);
                active_inner_command = innerCommandFrom(task.args);
            }
            const std::string session = sessionFrom(task.args);
            std::string error;
            auto result = submit(task.command, std::move(task.args), &error);
            {
                std::scoped_lock guard(worker_mutex);
                active_session.clear();
                active_inner_command.clear();
            }
            if (!result) {
                const bool cancelled = error.contains("aborted") || error.contains("shutting_down");
                if (!cancelled) pushLocalError(session, error);
            }
        }
    }

    static std::string sessionFrom(const Json &args) {
        const Json *session = field(args, "session");
        if (session == nullptr) session = field(args, "sessionId");
        return session != nullptr && session->isString() ? session->asString() : std::string();
    }

    void startWorker() {
        {
            std::scoped_lock guard(worker_mutex);
            worker_stop = false;
            queue.clear();
        }
#if defined(_WIN32)
        worker = std::thread([this] { workerLoop(); });
#else
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0) {
            // worker 线程同步执行 invoke 的 QuickJS step；sanitizer 下原生栈需求高于
            // macOS 默认的 512KiB，与 Host runtime 线程同档放宽到 64MiB。
            (void)pthread_attr_setstacksize(&attr, 64U << 20U);
            worker_pthread_active = pthread_create(
                                        &worker_pthread, &attr,
                                        [](void *arg) -> void * {
                                            static_cast<Impl *>(arg)->workerLoop();
                                            return nullptr;
                                        },
                                        this) == 0;
            pthread_attr_destroy(&attr);
        }
        if (!worker_pthread_active) {
            worker = std::thread([this] { workerLoop(); });
        }
#endif
    }

    void stopWorker() {
        std::string session;
        {
            std::scoped_lock guard(worker_mutex);
            worker_stop = true;
            queue.clear();
            session = active_session;
        }
        worker_cv.notify_all();
        if (!session.empty()) spawnCancel(session);
#if !defined(_WIN32)
        if (worker_pthread_active) {
            pthread_join(worker_pthread, nullptr);
            worker_pthread_active = false;
        }
#endif
        if (worker.joinable()) worker.join();
        std::vector<std::thread> toJoin;
        {
            std::scoped_lock guard(cancel_mutex);
            toJoin.swap(cancel_threads);
        }
        for (auto &thread : toJoin) {
            if (thread.joinable()) thread.join();
        }
    }
};

TuiBackend::TuiBackend() : m_impl(std::make_unique<Impl>()) {}

TuiBackend::~TuiBackend() { shutdown(); }

bool TuiBackend::running() const { return m_impl != nullptr && m_impl->host != nullptr; }

int TuiBackend::pollTimeoutMs() const { return 0; }

bool TuiBackend::start(const TuiLaunchOptions &options, std::string *error) {
    if (running()) return true;
    if (options.sessions_root.empty()) {
        if (error != nullptr) *error = "sessions root is empty";
        return false;
    }
    auto lock = InstanceLock::acquire(options.sessions_root);
    if (!lock) {
        if (error != nullptr) *error = lock.error();
        return false;
    }
    HostOptions hostOptions;
    hostOptions.sessionsRoot = options.sessions_root;
    hostOptions.extensionsDir = options.extensions_dir;
    hostOptions.builtinsBundlePath = options.builtins_bundle_path;
    auto host = Host::create(std::move(hostOptions));
    if (!host) {
        if (error != nullptr) *error = host.error().code + ": " + host.error().message;
        return false;
    }
    m_impl->lock = std::make_unique<InstanceLock>(std::move(*lock));
    m_impl->host = std::move(*host);
    m_impl->options = options;
    m_impl->startWorker();
    return true;
}

void TuiBackend::shutdown() {
    if (m_impl == nullptr) return;
    if (m_impl->host != nullptr) {
        m_impl->stopWorker();
        auto shutdown = m_impl->host->shutdown();
        (void)shutdown;
        m_impl->host.reset();
    }
    {
        std::scoped_lock guard(m_impl->local_mutex);
        m_impl->local_events.clear();
    }
    m_impl->lock.reset();
}

std::optional<Json> TuiBackend::submit(const std::string &command, Json args, std::string *error) {
    return m_impl->submit(command, std::move(args), error);
}

bool TuiBackend::submitAsync(const std::string &command, Json args) {
    if (m_impl == nullptr || m_impl->host == nullptr) return false;
    {
        std::scoped_lock guard(m_impl->worker_mutex);
        if (m_impl->worker_stop) return false;
        m_impl->queue.push_back(Impl::AsyncTask{command, std::move(args)});
    }
    m_impl->worker_cv.notify_one();
    return true;
}

bool TuiBackend::cancelActiveInvoke(const std::string &sessionId, const std::string &commandName) {
    if (m_impl == nullptr || m_impl->host == nullptr || sessionId.empty()) return false;
    const auto matches = [&](const std::string &command) {
        return commandName.empty() || command == commandName;
    };
    bool active = false;
    {
        std::scoped_lock guard(m_impl->worker_mutex);
        std::erase_if(m_impl->queue, [&](const Impl::AsyncTask &task) {
            return Impl::sessionFrom(task.args) == sessionId &&
                   matches(Impl::innerCommandFrom(task.args));
        });
        active = m_impl->active_session == sessionId && matches(m_impl->active_inner_command);
    }
    if (active) m_impl->spawnCancel(sessionId);
    return active;
}

std::vector<Json> TuiBackend::pollEvents(int maxEvents) {
    std::vector<Json> out;
    if (m_impl == nullptr || m_impl->host == nullptr) return out;
    {
        std::scoped_lock guard(m_impl->local_mutex);
        for (auto &event : m_impl->local_events) out.push_back(std::move(event));
        m_impl->local_events.clear();
    }
    const int remaining = std::max(0, maxEvents - static_cast<int>(out.size()));
    if (remaining == 0) return out;
    auto polled = m_impl->host->poll(remaining, 0);
    if (!polled) return out;
    for (auto &event : *polled) out.push_back(std::move(event));
    return out;
}

bool TuiBackend::openSession(const std::string &sessionId, bool readOnly, bool asSubagent,
                             std::string *error) {
    if (asSubagent) return openSubagentView(sessionId, error);
    Json args = thinking::kernel::objectOf(
        {{"session", Json(sessionId)},
         {"window", thinking::kernel::objectOf({{"max", Json(100)}, {"min", Json(50)}})}});
    if (readOnly) args.asObject().emplace("readOnly", Json(true));
    auto result = submit("openView", std::move(args), error);
    if (!result) return false;
    if (!view_id.empty()) {
        (void)submit("closeView", thinking::kernel::objectOf({{"view", Json(view_id)}}));
    }
    session_id = sessionId;
    read_only = readOnly;
    view_id = stringField(*result, "viewId");
    cursor = static_cast<std::uint64_t>(intField(*result, "cursor", 0));
    const Json *beforeValue = field(*result, "before");
    has_before = beforeValue != nullptr && beforeValue->isString();
    before = has_before ? beforeValue->asString() : std::string();
    entries = extractEntries(*result);
    docs.clear();
    if (const Json *docsValue = field(*result, "docs");
        docsValue != nullptr && docsValue->isObject()) {
        for (const auto &[name, value] : docsValue->asObject()) docs.emplace(name, value);
    }
    tasks = extractTasks(*result);
    live_targets.clear();
    live_run_id.clear();
    const Json *wake = field(*result, "wake");
    if (wake != nullptr && wake->isObject()) {
        wake_active = boolField(*wake, "active");
        const Json *at = field(*wake, "at");
        wake_has_at = at != nullptr && at->isInt();
        wake_at = wake_has_at ? at->asInt() : 0;
    } else {
        wake_active = false;
        wake_has_at = false;
        wake_at = 0;
    }
    return true;
}

bool TuiBackend::openSubagentView(const std::string &sessionId, std::string *error) {
    auto result = submit(
        "openView",
        thinking::kernel::objectOf(
            {{"session", Json(sessionId)},
             {"readOnly", Json(true)},
             {"asSubagent", Json(true)},
             {"window", thinking::kernel::objectOf({{"max", Json(100)}, {"min", Json(50)}})}}),
        error);
    if (!result) return false;
    if (!subagent_view_id.empty()) {
        (void)submit("closeView", thinking::kernel::objectOf({{"view", Json(subagent_view_id)}}));
    }
    subagent_session_id = sessionId;
    subagent_view_id = stringField(*result, "viewId");
    const Json *beforeValue = field(*result, "before");
    subagent_has_before = beforeValue != nullptr && beforeValue->isString();
    subagent_before = subagent_has_before ? beforeValue->asString() : std::string();
    subagent_entries = extractEntries(*result);
    return true;
}

bool TuiBackend::closeSubagentView() {
    if (subagent_view_id.empty()) {
        subagent_session_id.clear();
        subagent_entries.clear();
        return true;
    }
    auto result =
        submit("closeView", thinking::kernel::objectOf({{"view", Json(subagent_view_id)}}));
    subagent_view_id.clear();
    subagent_session_id.clear();
    subagent_entries.clear();
    subagent_has_before = false;
    subagent_before.clear();
    return result.has_value();
}

bool TuiBackend::loadEarlier(std::string *error) {
    if (view_id.empty() || !has_before) return true;
    auto result = submit(
        "loadEarlier",
        thinking::kernel::objectOf({{"view", Json(view_id)}, {"before", Json(before)}}), error);
    if (!result) return false;
    const Json *items = field(*result, "items");
    if (items != nullptr && items->isArray()) {
        std::vector<Json> earlier;
        for (const auto &item : items->asArray()) earlier.push_back(item);
        entries.insert(entries.begin(), earlier.begin(), earlier.end());
    }
    const Json *beforeValue = field(*result, "before");
    has_before = beforeValue != nullptr && beforeValue->isString();
    before = has_before ? beforeValue->asString() : std::string();
    return true;
}

bool TuiBackend::createSession(const std::string &cwd, const std::string &model,
                               const std::string &provider, std::string *sessionId,
                               std::string *error) {
    Json::Object args{{"cwd", Json(cwd.empty() ? std::filesystem::current_path().string() : cwd)},
                      {"title", Json("New session")}};
    if (!model.empty()) args.emplace("model", Json(model));
    if (!provider.empty()) args.emplace("provider", Json(provider));
    auto result = submit("createSession", Json(std::move(args)), error);
    if (!result) return false;
    *sessionId = stringField(*result, "sessionId");
    if (sessionId->empty()) {
        if (error != nullptr) *error = "createSession returned empty sessionId";
        return false;
    }
    return true;
}

bool TuiBackend::listSessions(Json *out, std::string *error) {
    auto result = submit("listSessions", Json::object(), error);
    if (!result) return false;
    *out = *result;
    return true;
}

bool TuiBackend::applyEvent(const Json &event) {
    const std::string type = stringField(event, "type");
    std::string summary = eventSummary(event);
    if (recent_events.size() >= 50) recent_events.erase(recent_events.begin());
    recent_events.push_back(std::move(summary));

    if (type == "view.commit") {
        const std::string view = stringField(event, "view");
        if (!view.empty() && view == subagent_view_id) {
            removeDropped(subagent_entries,
                          field(event, "dropped") != nullptr ? *field(event, "dropped") : Json());
            if (const Json *entriesValue = field(event, "entries")) {
                appendOrReplaceEntries(subagent_entries, *entriesValue);
            }
            const Json *beforeValue = field(event, "before");
            if (beforeValue != nullptr) {
                subagent_has_before = beforeValue->isString();
                subagent_before = subagent_has_before ? beforeValue->asString() : std::string();
            }
            return true;
        }
        const std::string eventSession = stringField(event, "session");
        if ((!eventSession.empty() && eventSession != session_id) || view != view_id) {
            return false;
        }
        removeDropped(entries,
                      field(event, "dropped") != nullptr ? *field(event, "dropped") : Json());
        if (const Json *entriesValue = field(event, "entries")) {
            appendOrReplaceEntries(entries, *entriesValue);
        }
        bool liveIdle = false;
        if (const Json *docsValue = field(event, "docs");
            docsValue != nullptr && docsValue->isArray()) {
            for (const auto &change : docsValue->asArray()) {
                const std::string name = stringField(change, "name");
                if (name.empty()) continue;
                const Json *value = field(change, "value");
                if (value == nullptr) continue;
                docs.insert_or_assign(name, *value);
                if (name == "live" && value->isObject()) {
                    const std::string status = stringField(*value, "status");
                    if (status != "running" && status != "waiting") liveIdle = true;
                }
            }
        }
        if (liveIdle) {
            live_targets.clear();
            live_run_id.clear();
        }
        if (const Json *tasksValue = field(event, "tasks")) mergeTasks(tasks, *tasksValue);
        const Json *beforeValue = field(event, "before");
        if (beforeValue != nullptr) {
            has_before = beforeValue->isString();
            before = has_before ? beforeValue->asString() : std::string();
        }
        cursor =
            static_cast<std::uint64_t>(intField(event, "seq", static_cast<std::int64_t>(cursor)));
        return true;
    }
    if (type == "live.patch") {
        if (stringField(event, "session") != session_id) return false;
        const std::string runId = stringField(event, "runId");
        if (runId != live_run_id) {
            live_targets.clear();
            live_run_id = runId;
        }
        if (const Json *deltas = field(event, "deltas"); deltas != nullptr && deltas->isArray()) {
            for (const auto &delta : deltas->asArray()) {
                const std::string target = stringField(delta, "target");
                if (target.empty()) continue;
                live_targets[target] += stringField(delta, "append");
            }
        }
        if (const Json *replace = field(event, "replace");
            replace != nullptr && replace->isArray()) {
            for (const auto &item : replace->asArray()) {
                const std::string target = stringField(item, "target");
                if (target.empty()) continue;
                const Json *value = field(item, "value");
                live_targets.insert_or_assign(
                    target,
                    value != nullptr && value->isString()
                        ? value->asString()
                        : (value != nullptr ? thinking::kernel::canonical(*value) : std::string()));
            }
        }
        return true;
    }
    if (type == "live.close") {
        if (stringField(event, "session") != session_id) return false;
        if (stringField(event, "runId") == live_run_id) {
            live_targets.clear();
            live_run_id.clear();
        }
        return true;
    }
    if (type == "wake") {
        if (stringField(event, "session") != session_id) return false;
        wake_active = boolField(event, "active");
        const Json *at = field(event, "at");
        wake_has_at = at != nullptr && at->isInt();
        wake_at = wake_has_at ? at->asInt() : 0;
        return true;
    }
    if (type == "task.changed") {
        if (stringField(event, "session") != session_id) return false;
        if (const Json *task = field(event, "task"); task != nullptr && task->isObject()) {
            mergeTasks(tasks, Json(Json::Array{*task}));
        }
        return true;
    }
    return false;
}

}  // namespace thinking::tui
