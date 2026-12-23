#include "runtime/js/pool.h"

#include <mutex>
#include <utility>

#include "runtime/js/context.h"

namespace thinking::runtime::js {

struct JsPool::Impl {
    JsLimits limits;
    mutable std::mutex mutex;
    JsRuntimeStats stats;
    std::vector<std::uint64_t> classIds;
};

JsPool::JsPool(JsLimits limits) : m_impl(std::make_unique<Impl>()) { m_impl->limits = limits; }

JsPool::~JsPool() = default;

std::expected<kernel::Json, kernel::Error> JsPool::eval(const std::string &source,
                                                        const kernel::Json &contextData,
                                                        std::int64_t nowMs) {
    EvalHooks hooks;
    hooks.checkpoint = contextData;
    hooks.nowMs = nowMs;
    {
        std::scoped_lock lock(m_impl->mutex);
        ++m_impl->stats.runtimesCreated;
        ++m_impl->stats.contextsCreated;
    }
    auto result = evaluateScript(source, hooks, m_impl->limits, false);
    {
        std::scoped_lock lock(m_impl->mutex);
        ++m_impl->stats.runtimesDisposed;
        ++m_impl->stats.contextsDisposed;
        if (result) m_impl->classIds.push_back(result->classId);
    }
    if (!result) return std::unexpected(result.error());
    return std::move(result->value);
}

std::expected<JsStepOutput, kernel::Error> JsPool::runStep(const JsStepRequest &request,
                                                           const JsStepCallbacks &callbacks) {
    EvalHooks hooks;
    hooks.taskId = request.taskId;
    hooks.sessionId = request.sessionId;
    hooks.phase = request.phase;
    hooks.checkpoint = request.checkpoint;
    hooks.sessionSnapshot = request.sessionSnapshot;
    hooks.config = request.config;
    hooks.nowMs = request.nowMs;
    if (callbacks.effect) hooks.effect = callbacks.effect;
    std::vector<kernel::Op> drafts;
    std::vector<kernel::Json> logs;
    hooks.draftOps = &drafts;
    hooks.logs = &logs;
    JsLimits limits = m_impl->limits;
    if (request.timeoutMs > 0) limits.timeoutMs = request.timeoutMs;
    {
        std::scoped_lock lock(m_impl->mutex);
        ++m_impl->stats.runtimesCreated;
        ++m_impl->stats.contextsCreated;
    }
    auto result = evaluateScript(request.script, hooks, limits, true);
    {
        std::scoped_lock lock(m_impl->mutex);
        ++m_impl->stats.runtimesDisposed;
        ++m_impl->stats.contextsDisposed;
        if (result) m_impl->classIds.push_back(result->classId);
    }
    if (!result) return std::unexpected(result.error());
    auto valid = validateOutcomeJson(result->value);
    if (!valid) return std::unexpected(valid.error());
    JsStepOutput output;
    output.outcome = std::move(result->value);
    output.draftOps = std::move(drafts);
    output.logs = std::move(logs);
    output.nowMs = result->nowMs;
    return output;
}

std::expected<kernel::Json, kernel::Error> JsPool::evalModule(const std::string &source,
                                                              const JsStepCallbacks &callbacks,
                                                              std::int64_t nowMs) {
    EvalHooks hooks;
    hooks.nowMs = nowMs;
    if (callbacks.effect) hooks.effect = callbacks.effect;
    {
        std::scoped_lock lock(m_impl->mutex);
        ++m_impl->stats.runtimesCreated;
        ++m_impl->stats.contextsCreated;
    }
    auto result = evaluateModule(source, hooks, m_impl->limits);
    {
        std::scoped_lock lock(m_impl->mutex);
        ++m_impl->stats.runtimesDisposed;
        ++m_impl->stats.contextsDisposed;
        if (result) m_impl->classIds.push_back(result->classId);
    }
    if (!result) return std::unexpected(result.error());
    return std::move(result->value);
}

JsRuntimeStats JsPool::stats() const {
    std::scoped_lock lock(m_impl->mutex);
    return m_impl->stats;
}

std::vector<std::uint64_t> JsPool::classIds() const {
    std::scoped_lock lock(m_impl->mutex);
    return m_impl->classIds;
}

}  // namespace thinking::runtime::js
