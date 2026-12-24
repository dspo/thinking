#include "thinking/host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#if !defined(_WIN32)
#include <pthread.h>
#endif

#include "kernel/log/open.h"
#include "kernel/task/scheduler.h"
#include "runtime/clock/clock.h"
#include "runtime/host/execution.h"
#include "runtime/host/host_context.h"
#include "runtime/js/pool.h"
#include "runtime/js/registry.h"

namespace thinking {

using kernel::Error;
using kernel::Json;
using kernel::objectOf;
using kernel::SessionStore;

struct Host::Impl {
    Impl(const HostOptions &options, runtime::Registry registry)
        : clock(options.clock), store(options.sessionsRoot), context{&store, &clock, &events} {
        context.registry = std::move(registry);
        context.extensionsDir = options.extensionsDir;
        context.builtinsBundlePath = options.builtinsBundlePath;
        context.hostPlatform = options.platform;
        if (context.hostPlatform.empty()) {
#if defined(__APPLE__)
            context.hostPlatform = "darwin";
#elif defined(_WIN32)
            context.hostPlatform = "win32";
#else
            context.hostPlatform = "linux";
#endif
        }
        context.hostShell = options.shell;
        if (context.hostShell.empty()) {
            const char *shell = std::getenv("SHELL");
            context.hostShell = shell != nullptr && *shell != '\0' ? shell : "/bin/sh";
        }
        context.grantedFiles = options.grantedFiles;
        context.grantedStores = options.grantedStores;
        if (const char *envStores = std::getenv("THINKING_GRANTED_STORE");
            envStores != nullptr && *envStores != '\0') {
            const std::string_view text(envStores);
            std::size_t start = 0;
            while (start <= text.size()) {
                const std::size_t comma = text.find(',', start);
                const std::string_view entry = comma == std::string_view::npos
                                                   ? text.substr(start)
                                                   : text.substr(start, comma - start);
                const std::size_t eq = entry.find('=');
                if (eq != std::string_view::npos && eq > 0 && eq + 1 < entry.size()) {
                    context.grantedStores.insert_or_assign(std::string(entry.substr(0, eq)),
                                                           std::string(entry.substr(eq + 1)));
                }
                if (comma == std::string_view::npos) break;
                start = comma + 1;
            }
        }
        if (!context.grantedStores.contains("opencode")) {
            const char *dbEnv = std::getenv("OPENCODE_DB");
            if (dbEnv != nullptr && *dbEnv != '\0') {
                context.grantedStores.emplace("opencode", dbEnv);
            } else if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0') {
                context.grantedStores.emplace("opencode", (std::filesystem::path(home) / ".local" /
                                                           "share" / "opencode" / "opencode.db")
                                                              .string());
            }
        }
        context.pool = &pool;
        startRuntimeThread();
    }

    void startRuntimeThread() {
#if defined(_WIN32)
        runtimeThread = std::thread([this] { runtimeLoop(); });
#else
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) {
            runtimeThread = std::thread([this] { runtimeLoop(); });
            return;
        }
        // QuickJS 的 JS_SetMaxStackSize 在 sanitizer 下按 16x 放宽；宿主工作线程需要足够
        // 原生栈，避免 ASan/UBSan/深层 async 在触达 JS 限制前撞上默认小栈（macOS 512KiB）。
        (void)pthread_attr_setstacksize(&attr, 64U << 20U);
        pthreadThreadActive = pthread_create(
                                  &pthreadThread, &attr,
                                  [](void *arg) -> void * {
                                      static_cast<Impl *>(arg)->runtimeLoop();
                                      return nullptr;
                                  },
                                  this) == 0;
        pthread_attr_destroy(&attr);
        if (!pthreadThreadActive) {
            runtimeThread = std::thread([this] { runtimeLoop(); });
        }
#endif
    }

    void notifyRuntime() {
        {
            std::scoped_lock lock(m_wakeMutex);
            wakeRequested.store(true);
        }
        m_wakeCv.notify_all();
    }

    void runtimeLoop() {
        // 只在有提交唤醒或最近 sleeping.until 到点时泵；空闲不再每 10ms 全量解码会话。
        auto deadline = std::chrono::steady_clock::now();
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(m_wakeMutex);
                if (m_stop) break;
                if (!wakeRequested.exchange(false)) {
                    if (deadline > std::chrono::steady_clock::now()) {
                        m_wakeCv.wait_until(lock, deadline,
                                            [this] { return m_stop || wakeRequested.load(); });
                    }
                    if (m_stop) break;
                    wakeRequested.store(false);
                }
            }
            if (shuttingDown.load()) break;
            const auto result = runtime::pumpHostSessions(context, store, clock, pool);
            const auto now = std::chrono::steady_clock::now();
            if (result.progressed) {
                deadline = now;
            } else {
                // 低频兜底扫描：外部直接写入会话（如 CLI/fixture）经缓存指纹检测变更后
                // 才触发全量加载；未变化时只是目录 stat + 缓存命中，成本很低。
                deadline = now + std::chrono::milliseconds(50);
                if (result.nextWakeAt) {
                    const std::int64_t delayMs =
                        std::max<std::int64_t>(10, *result.nextWakeAt - clock.nowMs());
                    deadline = std::min(deadline, now + std::chrono::milliseconds(delayMs));
                }
            }
        }
    }

    ~Impl() {
        stopThread();
        context.mcp.closeAll();
    }

    void stopThread() {
        {
            std::scoped_lock lock(m_wakeMutex);
            m_stop = true;
        }
        m_wakeCv.notify_all();
#if defined(_WIN32)
        if (runtimeThread.joinable()) runtimeThread.join();
#else
        if (pthreadThreadActive) {
            pthread_join(pthreadThread, nullptr);
            pthreadThreadActive = false;
        } else if (runtimeThread.joinable()) {
            runtimeThread.join();
        }
#endif
    }

    runtime::Clock clock;
    SessionStore store;
    runtime::EventQueue events;
    runtime::HostCommandContext context;
    runtime::js::JsPool pool;
    std::atomic<bool> shuttingDown{false};
    std::mutex m_wakeMutex;
    std::condition_variable m_wakeCv;
    bool m_stop = false;
    std::atomic<bool> wakeRequested{false};
    std::thread runtimeThread;
#if !defined(_WIN32)
    pthread_t pthreadThread{};
    bool pthreadThreadActive = false;
#endif
};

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
    runtime::RegistryLoadOptions loadOptions;
    loadOptions.extensionsDir = options.extensionsDir;
    loadOptions.builtinsBundlePath = options.builtinsBundlePath;
    auto registry = runtime::loadRegistry(loadOptions);
    if (!registry) return std::unexpected(registry.error());
    auto host = std::make_unique<Host>(std::move(options));
    host->m_impl = std::make_unique<Impl>(host->m_options, std::move(*registry));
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

namespace {

std::string commandSessionId(const Json &args) {
    if (!args.isObject()) return "";
    const Json *session = args.find("session");
    if (session == nullptr) session = args.find("sessionId");
    return session != nullptr && session->isString() ? session->asString() : "";
}

std::string commandStringArg(const Json &args, const char *key) {
    if (!args.isObject()) return "";
    const Json *value = args.find(key);
    return value != nullptr && value->isString() ? value->asString() : "";
}

// 长活 step 期间对活动会话的写命令：快速状态登记并返回（下一安全点由 runtime 线程排空）。
std::optional<std::expected<Json, Error>> deferActiveSessionCommand(
    runtime::HostCommandContext &context, const CommandEnvelope &command) {
    if (context.activeStepSession.empty()) return std::nullopt;
    const std::string session = commandSessionId(command.args);
    if (session.empty() || session != context.activeStepSession) return std::nullopt;
    const std::string &cmd = command.cmd;
    if (cmd == "sendInput") {
        const std::string text = commandStringArg(command.args, "text");
        const std::string mode = commandStringArg(command.args, "mode");
        if (text.empty())
            return std::expected<Json, Error>(
                std::unexpected(Error{"invalid_args", "text required"}));
        if (!mode.empty() && mode != "prompt" && mode != "steer" && mode != "follow_up") {
            return std::expected<Json, Error>(
                std::unexpected(Error{"invalid_args", "invalid mode"}));
        }
        context.pendingCommands.push_back(command);
        // 长活 step 期间延迟派发：不伪造 inboxId，真实结果由下一安全点落盘并通过 view.commit 可见。
        return objectOf({{"queued", Json(true)}, {"deferred", Json(true)}});
    }
    if (cmd == "approval") {
        const std::string key = commandStringArg(command.args, "key");
        const std::string decision = commandStringArg(command.args, "decision");
        if (key.empty() || (decision != "allow" && decision != "deny")) {
            return std::expected<Json, Error>(
                std::unexpected(Error{"invalid_args", "key/decision invalid"}));
        }
        context.pendingCommands.push_back(command);
        return objectOf({{"ok", Json(true)}, {"deferred", Json(true)}});
    }
    if (cmd == "abort") {
        context.pendingCommands.push_back(command);
        return objectOf({{"aborted", Json(true)}, {"deferred", Json(true)}});
    }
    if (cmd == "compact") {
        context.pendingCommands.push_back(command);
        return objectOf({{"queued", Json(true)}, {"deferred", Json(true)}});
    }
    if (cmd == "setModel" || cmd == "setEffort" || cmd == "setAccess" || cmd == "rename" ||
        cmd == "archive" || cmd == "invoke") {
        context.pendingCommands.push_back(command);
        return objectOf({{"ok", Json(true)}, {"deferred", Json(true)}});
    }
    return std::nullopt;
}

}  // namespace

std::expected<Json, Error> Host::submit(const CommandEnvelope &command) {
    if (!m_impl) return std::unexpected(Error{"invalid_state", "host not initialized"});
    if (m_impl->shuttingDown.load()) {
        return std::unexpected(Error{"shutting_down", "host is shutting down"});
    }
    std::string cancelSession;
    if (command.cmd == "abort" && command.args.isObject()) {
        const Json *session = command.args.find("session");
        if (session == nullptr) session = command.args.find("sessionId");
        if (session != nullptr && session->isString()) cancelSession = session->asString();
        m_impl->context.requestAbortCancel(cancelSession);
    }
    std::unique_lock<std::mutex> lock(m_impl->context.commandMutex);
    if (m_impl->shuttingDown.load()) {
        if (!cancelSession.empty()) m_impl->context.clearAbortCancel(cancelSession);
        return std::unexpected(Error{"shutting_down", "host is shutting down"});
    }
    if (command.cmd == "shutdown") {
        if (!cancelSession.empty()) m_impl->context.clearAbortCancel(cancelSession);
        if (!m_impl->context.activeStepSession.empty()) {
            m_impl->context.requestAbortCancel(m_impl->context.activeStepSession);
        }
        m_impl->shuttingDown.store(true);
        m_impl->events.close();
        lock.unlock();
        m_impl->stopThread();
        m_impl->context.mcp.closeAll();
        return objectOf({{"ok", Json(true)}});
    }
    if (auto deferred = deferActiveSessionCommand(m_impl->context, command); deferred.has_value()) {
        // 延迟命令保持 abort cancel 标志直到 drain 真正落盘；其余命令清理由 dispatch 负责。
        if (command.cmd == "abort") m_impl->notifyRuntime();
        return *deferred;
    }
    auto result = runtime::dispatchHostCommand(m_impl->context, command);
    if (!cancelSession.empty()) m_impl->context.clearAbortCancel(cancelSession);
    m_impl->notifyRuntime();
    return result;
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
    {
        std::scoped_lock lock(m_impl->context.commandMutex);
        if (!m_impl->context.activeStepSession.empty()) {
            m_impl->context.requestAbortCancel(m_impl->context.activeStepSession);
        }
    }
    m_impl->events.close();
    m_impl->stopThread();
    m_impl->context.mcp.closeAll();
    return {};
}

}  // namespace thinking
