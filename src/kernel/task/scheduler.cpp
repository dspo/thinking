#include "kernel/task/scheduler.h"

#include <algorithm>
#include <utility>

namespace thinking::kernel {

namespace {

bool completingActive(const SessionState &state, std::string_view taskId, int depth,
                      std::map<std::string, bool> *visiting) {
    if (depth > 64) return false;
    const auto guard = visiting->find(std::string(taskId));
    if (guard != visiting->end()) return guard->second;
    const auto it = state.tasks.find(std::string(taskId));
    if (it == state.tasks.end()) return false;
    const TaskRecord &task = it->second;
    if (task.status == "pending" || task.status == "running") return true;
    if (task.status != "completing") return false;
    bool active = false;
    for (const auto &[childId, child] : state.tasks) {
        if (child.owner && *child.owner == task.id) {
            if (completingActive(state, childId, depth + 1, visiting)) {
                active = true;
                break;
            }
        }
    }
    (*visiting)[task.id] = active;
    return active;
}

bool taskIsActive(const SessionState &state, const TaskRecord &task,
                  std::map<std::string, bool> *visiting) {
    if (task.status == "pending" || task.status == "running") return true;
    if (task.status == "completing") {
        return completingActive(state, task.id, 0, visiting);
    }
    return false;
}

}  // namespace

WakeState wakeState(const SessionState &state, int inFlightEffects) {
    bool active = inFlightEffects > 0;
    std::map<std::string, bool> visiting;
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        if (taskIsActive(state, task, &visiting)) {
            active = true;
            break;
        }
    }
    WakeState result;
    result.active = active;
    if (active) return result;
    std::optional<std::int64_t> minimum;
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        if (task.status == "sleeping" && task.until) {
            if (!minimum || *task.until < *minimum) minimum = task.until;
        }
    }
    result.at = minimum;
    return result;
}

Scheduler::Scheduler(SessionState *state, SchedulerCommitFn commit, SchedulerOptions options,
                     SessionTerminalFn sessionTerminal)
    : m_state(state),
      m_commit(std::move(commit)),
      m_options(std::move(options)),
      m_sessionTerminal(std::move(sessionTerminal)) {}

void Scheduler::cleanupInFlight() {
    for (auto it = m_inFlight.begin(); it != m_inFlight.end();) {
        const auto taskIt = m_state->tasks.find(it->first);
        if (taskIt == m_state->tasks.end() || taskIt->second.status != "running" ||
            taskIt->second.attempt != it->second) {
            it = m_inFlight.erase(it);
        } else {
            ++it;
        }
    }
}

bool Scheduler::isInFlight(std::string_view taskId, int attempt) const {
    const auto it = m_inFlight.find(std::string(taskId));
    return it != m_inFlight.end() && it->second == attempt;
}

void Scheduler::markCompleted(std::string_view taskId, int attempt) {
    const auto it = m_inFlight.find(std::string(taskId));
    if (it != m_inFlight.end() && it->second == attempt) m_inFlight.erase(it);
}

bool Scheduler::ownerReady(const TaskRecord &task) const {
    if (!task.owner) return true;
    const auto ownerIt = m_state->tasks.find(*task.owner);
    if (ownerIt == m_state->tasks.end()) return true;  // orphan treated as root
    const std::string &status = ownerIt->second.status;
    return status != "done" && status != "failed";
}

std::expected<std::vector<StepRequest>, Error> Scheduler::pump(std::int64_t nowMs) {
    if (m_state == nullptr) {
        return std::unexpected(Error{"invalid_op", "scheduler has no state"});
    }
    cleanupInFlight();

    // 1) 唤醒扫描：waiting 满足、sleeping 到点、崩溃遗留 running（非本次在飞）→ requeue。
    std::vector<Op> wakeOps;
    for (const auto &[id, task] : m_state->tasks) {
        bool wake = false;
        if (task.status == "waiting") {
            wake = waitingSatisfied(*m_state, task.waitingOn, m_sessionTerminal);
        } else if (task.status == "sleeping") {
            wake = task.until.has_value() && *task.until <= nowMs;
        } else if (task.status == "running" && !isInFlight(id, task.attempt)) {
            wake = true;
        }
        if (wake) {
            TaskOp requeue;
            requeue.type = "requeue";
            requeue.id = id;
            wakeOps.emplace_back(std::move(requeue));
        }
    }
    if (!wakeOps.empty()) {
        auto committed = m_commit(std::move(wakeOps));
        if (!committed) return std::unexpected(committed.error());
    }

    // 2) ready 集合：pending + owner 存活/孤儿，按创建序。
    struct Candidate {
        std::string id;
        std::uint64_t createdAt = 0;
        std::vector<std::string> locks;
    };
    std::vector<Candidate> ready;
    int runningCount = 0;
    std::map<std::string, int> heldLocks;
    for (const auto &[id, task] : m_state->tasks) {
        if (task.status == "running") {
            ++runningCount;
            for (const auto &lock : task.locks) heldLocks[lock] += 1;
            continue;
        }
        if (task.status != "pending" || !ownerReady(task)) continue;
        ready.push_back(Candidate{id, task.createdAt, task.locks});
    }
    std::ranges::sort(ready, [](const Candidate &a, const Candidate &b) {
        if (a.createdAt != b.createdAt) return a.createdAt < b.createdAt;
        return a.id < b.id;
    });

    std::vector<Op> startOps;
    std::vector<std::string> selected;
    for (const auto &candidate : ready) {
        if (runningCount >= m_options.maxParallel) break;
        const bool conflict = std::ranges::any_of(
            candidate.locks, [&heldLocks](const std::string &lock) { return heldLocks[lock] > 0; });
        if (conflict) continue;
        TaskOp start;
        start.type = "start";
        start.id = candidate.id;
        startOps.emplace_back(std::move(start));
        selected.push_back(candidate.id);
        ++runningCount;
        for (const auto &lock : candidate.locks) heldLocks[lock] += 1;
    }
    if (!startOps.empty()) {
        auto committed = m_commit(std::move(startOps));
        if (!committed) return std::unexpected(committed.error());
        for (const auto &id : selected) {
            const auto it = m_state->tasks.find(id);
            if (it == m_state->tasks.end()) continue;
            m_inFlight[id] = it->second.attempt;
        }
    }

    std::vector<StepRequest> requests;
    requests.reserve(selected.size());
    for (const auto &id : selected) {
        const auto it = m_state->tasks.find(id);
        if (it == m_state->tasks.end()) continue;
        StepRequest request;
        request.taskId = it->second.id;
        request.name = it->second.name;
        request.version = it->second.version;
        request.phase = it->second.phase;
        request.sessionId = m_options.sessionId;
        request.attempt = it->second.attempt;
        request.checkpoint = it->second.checkpoint;
        requests.push_back(std::move(request));
    }
    return requests;
}

}  // namespace thinking::kernel
