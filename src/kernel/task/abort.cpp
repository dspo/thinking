#include "kernel/task/abort.h"

#include <algorithm>
#include <set>
#include <utility>

#include "kernel/task/ownership.h"

namespace thinking::kernel {

namespace {

TaskOp failAbortedOp(const std::string &taskId) {
    TaskOp op;
    op.type = "fail";
    op.id = taskId;
    op.error = "aborted";
    op.errorKind = "aborted";
    return op;
}

}  // namespace

AbortCoordinator::AbortCoordinator(SessionState *state, OwnershipCommitFn commit,
                                   StepCancelFn cancelStep, SessionTerminalFn sessionTerminal)
    : m_state(state),
      m_commit(std::move(commit)),
      m_cancelStep(std::move(cancelStep)),
      m_sessionTerminal(std::move(sessionTerminal)) {}

std::vector<std::string> AbortCoordinator::subtreePostOrder() const {
    return ownershipPostOrder(*m_state, m_root);
}

bool AbortCoordinator::isAbortPending(std::string_view taskId) const {
    if (m_aborted.end() != std::ranges::find(m_aborted, std::string(taskId))) return false;
    if (m_waiting.contains(std::string(taskId))) return true;
    const auto it = m_state->tasks.find(std::string(taskId));
    if (it == m_state->tasks.end()) return false;
    if (isTerminalStatus(it->second.status)) return false;
    const auto subtree = subtreePostOrder();
    return std::ranges::find(subtree, std::string(taskId)) != subtree.end();
}

AbortProgress AbortCoordinator::progress() const {
    AbortProgress result;
    result.abortedIds = m_aborted;
    for (const auto &[id, attempt] : m_waiting) {
        (void)attempt;
        result.waitingFor.push_back(id);
    }
    const auto rootIt = m_state->tasks.find(m_root);
    result.done = m_waiting.empty() && rootIt != m_state->tasks.end() &&
                  isTerminalStatus(rootIt->second.status);
    if (!result.done) {
        for (const auto &id : subtreePostOrder()) {
            const auto it = m_state->tasks.find(id);
            if (it == m_state->tasks.end() || it->second.status != "completing") continue;
            for (const auto &sessionId : ownedSessionIds(*m_state, id)) {
                if (!m_sessionTerminal || !m_sessionTerminal(sessionId)) {
                    result.waitingFor.push_back("session:" + sessionId);
                }
            }
        }
    }
    return result;
}

std::expected<AbortProgress, Error> AbortCoordinator::requestAbort(std::string_view taskId) {
    if (m_state == nullptr) return std::unexpected(Error{"invalid_op", "no state"});
    if (!m_state->tasks.contains(std::string(taskId))) {
        return std::unexpected(Error{"task_not_found", "task not found"});
    }
    m_root = std::string(taskId);
    m_waiting.clear();
    m_deferred.clear();
    m_aborted.clear();
    return process();
}

std::expected<AbortProgress, Error> AbortCoordinator::advance() { return process(); }

std::expected<AbortProgress, Error> AbortCoordinator::onStepSettled(std::string_view taskId,
                                                                    int attempt) {
    if (m_inAdvance) {
        m_deferred.emplace_back(std::string(taskId), attempt);
        return progress();
    }
    const std::string id(taskId);
    const auto waitIt = m_waiting.find(id);
    if (waitIt == m_waiting.end() || waitIt->second != attempt) {
        return progress();
    }
    m_waiting.erase(waitIt);
    const auto taskIt = m_state->tasks.find(id);
    if (taskIt != m_state->tasks.end() && taskIt->second.status == "running" &&
        taskIt->second.attempt == attempt) {
        auto committed = m_commit({Op{failAbortedOp(id)}});
        if (!committed) return std::unexpected(committed.error());
        m_aborted.push_back(id);
    }
    return process();
}

void AbortCoordinator::handleSettledCallback(const std::string &taskId, int attempt) {
    const auto result = onStepSettled(taskId, attempt);
    if (!result) m_callbackError = result.error();
}

std::expected<AbortProgress, Error> AbortCoordinator::process() {
    if (m_callbackError) {
        const Error error = *m_callbackError;
        m_callbackError.reset();
        return std::unexpected(error);
    }
    if (m_inAdvance) return progress();
    m_inAdvance = true;
    while (true) {
        const auto subtree = subtreePostOrder();
        // 1) 非 running 的未终态物立即 fail（同一批，后序）。
        std::vector<Op> immediate;
        std::vector<std::string> immediateIds;
        for (const auto &id : subtree) {
            const auto it = m_state->tasks.find(id);
            if (it == m_state->tasks.end()) continue;
            const std::string &status = it->second.status;
            if ((status == "pending" || status == "waiting" || status == "sleeping") &&
                allOwnedTerminal(*m_state, id, m_sessionTerminal)) {
                immediate.emplace_back(failAbortedOp(id));
                immediateIds.push_back(id);
            }
        }
        if (!immediate.empty()) {
            auto committed = m_commit(std::move(immediate));
            if (!committed) {
                m_inAdvance = false;
                return std::unexpected(committed.error());
            }
            m_aborted.insert(m_aborted.end(), immediateIds.begin(), immediateIds.end());
            continue;
        }

        // 2) running 物发起取消并等待落定。
        std::vector<Op> noCancelFails;
        std::vector<std::string> noCancelIds;
        for (const auto &id : subtree) {
            const auto it = m_state->tasks.find(id);
            if (it == m_state->tasks.end() || it->second.status != "running") continue;
            if (m_waiting.contains(id)) continue;
            if (!allOwnedTerminal(*m_state, id, m_sessionTerminal)) continue;
            const int attempt = it->second.attempt;
            if (!m_cancelStep) {
                noCancelFails.emplace_back(failAbortedOp(id));
                noCancelIds.push_back(id);
                continue;
            }
            m_waiting[id] = attempt;
            m_cancelStep(id, attempt, [this, id, attempt] { handleSettledCallback(id, attempt); });
        }
        if (!noCancelFails.empty()) {
            auto committed = m_commit(std::move(noCancelFails));
            if (!committed) {
                m_inAdvance = false;
                return std::unexpected(committed.error());
            }
            m_aborted.insert(m_aborted.end(), noCancelIds.begin(), noCancelIds.end());
            continue;
        }

        // 3) 处理同步取消回调产生的 deferred settle。
        if (!m_deferred.empty()) {
            std::vector<std::pair<std::string, int>> settles = std::move(m_deferred);
            m_deferred.clear();
            std::vector<Op> failOps;
            std::vector<std::string> failedIds;
            for (const auto &[id, attempt] : settles) {
                const auto waitIt = m_waiting.find(id);
                if (waitIt == m_waiting.end() || waitIt->second != attempt) continue;
                m_waiting.erase(waitIt);
                const auto taskIt = m_state->tasks.find(id);
                if (taskIt != m_state->tasks.end() && taskIt->second.status == "running" &&
                    taskIt->second.attempt == attempt) {
                    failOps.emplace_back(failAbortedOp(id));
                    failedIds.push_back(id);
                }
            }
            if (!failOps.empty()) {
                auto committed = m_commit(std::move(failOps));
                if (!committed) {
                    m_inAdvance = false;
                    return std::unexpected(committed.error());
                }
                m_aborted.insert(m_aborted.end(), failedIds.begin(), failedIds.end());
            }
            continue;
        }

        // 4) completing 物在所有物终态后 fail（一次一个，保证后序）。
        bool failedCompleting = false;
        for (const auto &id : subtree) {
            const auto it = m_state->tasks.find(id);
            if (it == m_state->tasks.end() || it->second.status != "completing") continue;
            if (!allOwnedTerminal(*m_state, id, m_sessionTerminal)) continue;
            auto committed = m_commit({Op{failAbortedOp(id)}});
            if (!committed) {
                m_inAdvance = false;
                return std::unexpected(committed.error());
            }
            m_aborted.push_back(id);
            failedCompleting = true;
            break;
        }
        if (failedCompleting) continue;
        break;
    }
    m_inAdvance = false;
    return progress();
}

}  // namespace thinking::kernel
