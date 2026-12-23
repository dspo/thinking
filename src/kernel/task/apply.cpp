#include <algorithm>
#include <utility>

#include "kernel/task/step.h"
#include "kernel/task/transition.h"

namespace thinking::kernel {

namespace {

bool hasIncompleteOwnedTask(const SessionState &state, std::string_view taskId) {
    return std::ranges::any_of(state.tasks, [taskId](const auto &entry) {
        const auto &task = entry.second;
        return task.owner && *task.owner == taskId && task.status != "done" &&
               task.status != "failed";
    });
}

TaskOp baseTaskOp(std::string type, std::string id) {
    TaskOp op;
    op.type = std::move(type);
    op.id = std::move(id);
    return op;
}

}  // namespace

std::optional<StepRequest> stepRequestFor(const SessionState &state, std::string_view sessionId,
                                          std::string_view taskId) {
    const auto it = state.tasks.find(std::string(taskId));
    if (it == state.tasks.end()) return std::nullopt;
    const TaskRecord &task = it->second;
    StepRequest request;
    request.taskId = task.id;
    request.name = task.name;
    request.version = task.version;
    request.phase = task.phase;
    request.sessionId = std::string(sessionId);
    request.attempt = task.attempt;
    request.checkpoint = task.checkpoint;
    return request;
}

std::expected<std::optional<TaskOp>, Error> resolveTaskVersion(const SessionState &state,
                                                               const TaskCatalog &catalog,
                                                               std::string_view taskId) {
    const auto it = state.tasks.find(std::string(taskId));
    if (it == state.tasks.end()) {
        return std::unexpected(Error{"task_not_found", "task not found"});
    }
    const TaskRecord &task = it->second;
    if (catalog.find(task.name, task.version)) return std::optional<TaskOp>{};
    auto latest = catalog.findLatest(task.name);
    if (!latest || latest->version == task.version) {
        return std::unexpected(
            Error{"definition_version_mismatch", "no compatible task definition"});
    }
    const Json *checkpoint = task.checkpoint ? &*task.checkpoint : nullptr;
    auto migrated = catalog.migrate(task.name, task.version, latest->version, checkpoint);
    if (!migrated) return std::unexpected(migrated.error());
    if (!migrated->has_value()) {
        return std::unexpected(
            Error{"definition_version_mismatch", "no migration path for task definition"});
    }
    TaskOp upgrade = baseTaskOp("upgrade", task.id);
    upgrade.version = latest->version;
    upgrade.checkpoint = **migrated;
    return std::optional<TaskOp>{std::move(upgrade)};
}

std::expected<std::vector<Op>, Error> applyOutcome(const SessionState &state,
                                                   const TaskCatalog &catalog,
                                                   std::string_view taskId, int attempt,
                                                   const Outcome &outcome) {
    const auto it = state.tasks.find(std::string(taskId));
    if (it == state.tasks.end()) {
        return std::unexpected(Error{"task_not_found", "task not found"});
    }
    const TaskRecord &task = it->second;
    if (task.attempt != attempt) {
        return std::unexpected(Error{"stale_attempt", "stale step attempt"});
    }
    if (task.status != "running") {
        return std::unexpected(Error{"invalid_task_op", "task is not running"});
    }
    auto meta = catalog.find(task.name, task.version);
    if (!meta) {
        return std::unexpected(Error{"definition_version_mismatch", "task definition missing"});
    }
    const std::string effectivePhase = outcome.nextPhase.empty() ? task.phase : outcome.nextPhase;
    if (!phaseExists(*meta, effectivePhase)) {
        return std::unexpected(Error{"invalid_step_outcome", "phase not in task definition"});
    }

    std::vector<Op> ops;
    ops.reserve(outcome.draftOps.size() + outcome.effectResults.size() + 1);
    for (const auto &op : outcome.draftOps) ops.push_back(op);
    for (const auto &effect : outcome.effectResults) ops.emplace_back(effect);

    switch (outcome.kind) {
        case OutcomeKind::Done: {
            std::string type = hasIncompleteOwnedTask(state, task.id) ? "completing" : "done";
            TaskOp taskOp = baseTaskOp(std::move(type), task.id);
            if (outcome.result) taskOp.result = outcome.result;
            ops.emplace_back(std::move(taskOp));
            break;
        }
        case OutcomeKind::Failed: {
            TaskOp taskOp = baseTaskOp("fail", task.id);
            taskOp.error = outcome.error.empty() ? "failed" : outcome.error;
            taskOp.errorKind = "failed";
            ops.emplace_back(std::move(taskOp));
            break;
        }
        case OutcomeKind::Waiting: {
            if (outcome.waitingOn.empty()) {
                return std::unexpected(
                    Error{"invalid_step_outcome", "waitingOn must be non-empty"});
            }
            for (const auto &token : outcome.waitingOn) {
                if (!isValidWaitingOnToken(token)) {
                    return std::unexpected(
                        Error{"invalid_step_outcome", "invalid waitingOn token"});
                }
            }
            TaskOp taskOp = baseTaskOp("wait", task.id);
            taskOp.waitingOn = outcome.waitingOn;
            if (outcome.checkpoint) taskOp.checkpoint = outcome.checkpoint;
            if (!outcome.nextPhase.empty()) taskOp.phase = outcome.nextPhase;
            ops.emplace_back(std::move(taskOp));
            break;
        }
        case OutcomeKind::Sleeping: {
            TaskOp taskOp = baseTaskOp("sleep", task.id);
            taskOp.until = outcome.until;
            if (outcome.checkpoint) taskOp.checkpoint = outcome.checkpoint;
            if (!outcome.nextPhase.empty()) taskOp.phase = outcome.nextPhase;
            ops.emplace_back(std::move(taskOp));
            break;
        }
        case OutcomeKind::Yield: {
            TaskOp taskOp = baseTaskOp("requeue", task.id);
            if (outcome.checkpoint) taskOp.checkpoint = outcome.checkpoint;
            if (!outcome.nextPhase.empty()) taskOp.phase = outcome.nextPhase;
            ops.emplace_back(std::move(taskOp));
            break;
        }
    }
    return ops;
}

}  // namespace thinking::kernel
