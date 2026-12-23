#include "thinking/host.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>
#include <utility>

#include "kernel/log/open.h"
#include "kernel/task/scheduler.h"
#include "runtime/clock/clock.h"
#include "runtime/host/host_context.h"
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
    runtime::HostCommandContext context;
    std::mutex commandMutex;
    std::atomic<bool> shuttingDown{false};
    std::mutex m_wakeMutex;
    std::condition_variable m_wakeCv;
    bool m_stop = false;
    std::thread runtimeThread;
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
    std::scoped_lock lock(m_impl->commandMutex);
    if (m_impl->shuttingDown.load()) {
        return std::unexpected(Error{"shutting_down", "host is shutting down"});
    }
    if (command.cmd == "shutdown") {
        m_impl->shuttingDown.store(true);
        m_impl->events.close();
        m_impl->stopThread();
        return objectOf({{"ok", Json(true)}});
    }
    return runtime::dispatchHostCommand(m_impl->context, command);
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
