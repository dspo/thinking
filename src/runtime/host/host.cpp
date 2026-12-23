#include "thinking/host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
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
        // QuickJS 的 JS_SetMaxStackSize 为 1MiB；宿主工作线程需要足够原生栈，
        // 避免 ASan/深层 async 在触达 JS 限制前撞上默认小线程栈（macOS 512KiB）。
        (void)pthread_attr_setstacksize(&attr, 8U << 20U);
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
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(m_wakeMutex);
                if (m_stop) break;
                m_wakeCv.wait_for(lock, std::chrono::milliseconds(10),
                                  [this] { return m_stop || wakeRequested.load(); });
                wakeRequested.store(false);
                if (m_stop) break;
            }
            bool progressed = false;
            {
                std::scoped_lock lock(commandMutex);
                if (shuttingDown.load()) break;
                progressed = runtime::pumpHostSessions(context, store, clock, pool);
            }
            if (progressed) notifyRuntime();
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
    std::mutex commandMutex;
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
    std::scoped_lock lock(m_impl->commandMutex);
    if (m_impl->shuttingDown.load()) {
        if (!cancelSession.empty()) m_impl->context.clearAbortCancel(cancelSession);
        return std::unexpected(Error{"shutting_down", "host is shutting down"});
    }
    if (command.cmd == "shutdown") {
        if (!cancelSession.empty()) m_impl->context.clearAbortCancel(cancelSession);
        m_impl->shuttingDown.store(true);
        m_impl->events.close();
        m_impl->stopThread();
        m_impl->context.mcp.closeAll();
        return objectOf({{"ok", Json(true)}});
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
    m_impl->events.close();
    m_impl->stopThread();
    m_impl->context.mcp.closeAll();
    return {};
}

}  // namespace thinking
