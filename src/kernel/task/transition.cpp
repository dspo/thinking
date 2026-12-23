#include "kernel/task/transition.h"

#include <utility>

#include "kernel/common/ids.h"

namespace thinking::kernel {

bool isValidWaitingOnToken(std::string_view token) {
    if (token.starts_with("signal:")) return token.size() > 7;
    if (token.starts_with("task:")) return token.size() > 5;
    if (token.starts_with("session:")) return token.size() > 8;
    return false;
}

bool isRecoveredRunning(const TaskRecord &task, bool inFlight) {
    return task.status == "running" && !inFlight;
}

std::expected<TaskApplyResult, Error> applyTaskOp(SessionState *state, const TaskOp &op,
                                                  std::uint64_t seq) {
    if (op.type == "create") {
        if (state->tasks.contains(op.id)) {
            return std::unexpected(Error{"invalid_task_op", "task already exists"});
        }
        if (!op.name || !op.version || !op.phase || op.name->empty() || op.phase->empty() ||
            !isValidSemver(*op.version)) {
            return std::unexpected(Error{"invalid_task_op", "invalid create fields"});
        }
        TaskRecord record;
        record.id = op.id;
        record.name = *op.name;
        record.version = *op.version;
        record.status = "pending";
        record.phase = *op.phase;
        record.owner = op.owner;
        record.checkpoint = op.checkpoint;
        record.locks = op.locks;
        record.createdAt = seq;
        record.updatedAt = seq;
        state->tasks.emplace(op.id, std::move(record));
        return TaskApplyResult{op.id};
    }
    const auto it = state->tasks.find(op.id);
    if (it == state->tasks.end()) {
        return std::unexpected(Error{"invalid_task_op", "task does not exist"});
    }
    TaskRecord &task = it->second;
    if (op.type == "start") {
        if (task.status != "pending") {
            return std::unexpected(Error{"invalid_task_op", "start requires pending"});
        }
        task.status = "running";
        task.attempt += 1;
        task.updatedAt = seq;
        return TaskApplyResult{};
    }
    if (op.type == "wait") {
        if (task.status != "running" || op.waitingOn.empty()) {
            return std::unexpected(Error{"invalid_task_op", "wait requires running + waitingOn"});
        }
        for (const auto &token : op.waitingOn) {
            if (!isValidWaitingOnToken(token)) {
                return std::unexpected(Error{"invalid_task_op", "invalid waitingOn token"});
            }
        }
        if (op.phase && op.phase->empty()) {
            return std::unexpected(Error{"invalid_task_op", "empty phase"});
        }
        task.status = "waiting";
        task.waitingOn = op.waitingOn;
        task.until.reset();
        if (op.checkpoint) task.checkpoint = op.checkpoint;
        if (op.phase) task.phase = *op.phase;
        task.updatedAt = seq;
        return TaskApplyResult{};
    }
    if (op.type == "sleep") {
        if (task.status != "running" || !op.until) {
            return std::unexpected(Error{"invalid_task_op", "sleep requires running + until"});
        }
        if (op.phase && op.phase->empty()) {
            return std::unexpected(Error{"invalid_task_op", "empty phase"});
        }
        task.status = "sleeping";
        task.until = op.until;
        task.waitingOn.clear();
        if (op.checkpoint) task.checkpoint = op.checkpoint;
        if (op.phase) task.phase = *op.phase;
        task.updatedAt = seq;
        return TaskApplyResult{};
    }
    if (op.type == "requeue") {
        // ADR 0002：等待/睡眠唤醒需要提交 requeue，因此除 running 外也允许
        // waiting/sleeping（log.md §3.3 的 running 行与 kernel.md §4.4 冲突以唤醒语义为准）。
        if (task.status != "running" && task.status != "waiting" && task.status != "sleeping") {
            return std::unexpected(Error{"invalid_task_op", "requeue requires active state"});
        }
        if (op.phase && op.phase->empty()) {
            return std::unexpected(Error{"invalid_task_op", "empty phase"});
        }
        task.status = "pending";
        task.waitingOn.clear();
        task.until.reset();
        if (op.checkpoint) task.checkpoint = op.checkpoint;
        if (op.phase) task.phase = *op.phase;
        task.updatedAt = seq;
        return TaskApplyResult{};
    }
    if (op.type == "completing") {
        if (task.status != "running") {
            return std::unexpected(Error{"invalid_task_op", "completing requires running"});
        }
        task.status = "completing";
        if (op.result) task.result = op.result;
        task.updatedAt = seq;
        return TaskApplyResult{};
    }
    if (op.type == "done") {
        if (task.status != "running" && task.status != "completing") {
            return std::unexpected(Error{"invalid_task_op", "done requires running/completing"});
        }
        if (task.status == "completing") {
            for (const auto &[childId, child] : state->tasks) {
                if (child.owner && *child.owner == task.id && child.status != "done" &&
                    child.status != "failed") {
                    return std::unexpected(
                        Error{"invalid_task_op", "done while owned task incomplete"});
                }
            }
        }
        task.status = "done";
        if (op.result) task.result = op.result;
        task.waitingOn.clear();
        task.until.reset();
        task.updatedAt = seq;
        return TaskApplyResult{};
    }
    if (op.type == "fail") {
        if (task.status != "pending" && task.status != "running" && task.status != "waiting" &&
            task.status != "sleeping" && task.status != "completing") {
            return std::unexpected(Error{"invalid_task_op", "fail from invalid state"});
        }
        task.status = "failed";
        task.error = op.error;
        task.errorKind = op.errorKind.value_or("");
        task.waitingOn.clear();
        task.until.reset();
        task.updatedAt = seq;
        return TaskApplyResult{};
    }
    if (op.type == "upgrade") {
        if (task.status != "pending" && task.status != "waiting" && task.status != "sleeping") {
            return std::unexpected(Error{"invalid_task_op", "upgrade from invalid state"});
        }
        if (!op.version || !isValidSemver(*op.version)) {
            return std::unexpected(Error{"invalid_task_op", "invalid upgrade version"});
        }
        task.version = *op.version;
        if (op.checkpoint) task.checkpoint = op.checkpoint;
        task.updatedAt = seq;
        return TaskApplyResult{};
    }
    return std::unexpected(Error{"invalid_task_op", "unknown task op type"});
}

}  // namespace thinking::kernel
