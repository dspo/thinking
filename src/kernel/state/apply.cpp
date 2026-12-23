#include "kernel/state/apply.h"

#include <type_traits>
#include <utility>

#include "kernel/common/ids.h"

namespace thinking::kernel {

namespace {

bool validWaitToken(std::string_view token) {
    if (token.starts_with("signal:")) return token.size() > 7;
    if (token.starts_with("task:")) return token.size() > 5;
    if (token.starts_with("session:")) return token.size() > 8;
    return false;
}

std::expected<void, Error> applyEntry(SessionState *state, const EntryOp &op, std::uint64_t seq,
                                      std::uint64_t *entryCount, CommitInfo *info) {
    const std::string id = entryId(seq, (*entryCount)++);
    std::optional<std::string> parent = state->head;
    if (op.parent) {
        if (!state->entries.contains(*op.parent)) {
            return std::unexpected(Error{"invalid_op", "entry parent does not exist"});
        }
        parent = op.parent;
    }
    Entry entry;
    entry.id = id;
    entry.kind = op.kind;
    entry.body = op.body;
    entry.parentId = parent;
    entry.seq = seq;
    state->entries.emplace(id, std::move(entry));
    state->entryOrder.push_back(id);
    state->head = id;
    info->entryIds.push_back(id);
    return {};
}

std::expected<void, Error> applyDoc(SessionState *state, const DocOp &op) {
    if (!isValidDocName(op.name)) {
        return std::unexpected(Error{"invalid_op", "invalid doc name"});
    }
    const bool core = isCoreDocName(op.name);
    if (!core && !op.name.starts_with("x.")) {
        return std::unexpected(Error{"invalid_op", "unknown doc name"});
    }
    if ((core && op.v != 1) || op.v < 1) {
        return std::unexpected(Error{"doc_version_unsupported", "doc version unsupported"});
    }
    const auto it = state->docs.find(op.name);
    if (it != state->docs.end() && it->second.v != op.v) {
        return std::unexpected(Error{"doc_version_unsupported", "doc version mismatch"});
    }
    state->docs[op.name] = DocRecord{op.v, op.value};
    return {};
}

std::expected<void, Error> applyTask(SessionState *state, const TaskOp &op, std::uint64_t seq,
                                     std::uint64_t *createCount, CommitInfo *info) {
    if (op.type == "create") {
        const std::string derived = taskId(seq, (*createCount)++);
        if (op.id != derived) {
            return std::unexpected(Error{"invalid_task_op", "create id not derived"});
        }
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
        info->taskIds.push_back(op.id);
        return {};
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
        return {};
    }
    if (op.type == "wait") {
        if (task.status != "running" || op.waitingOn.empty()) {
            return std::unexpected(Error{"invalid_task_op", "wait requires running + waitingOn"});
        }
        for (const auto &token : op.waitingOn) {
            if (!validWaitToken(token)) {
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
        return {};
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
        return {};
    }
    if (op.type == "requeue") {
        if (task.status != "running") {
            return std::unexpected(Error{"invalid_task_op", "requeue requires running"});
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
        return {};
    }
    if (op.type == "completing") {
        if (task.status != "running") {
            return std::unexpected(Error{"invalid_task_op", "completing requires running"});
        }
        task.status = "completing";
        if (op.result) task.result = op.result;
        task.updatedAt = seq;
        return {};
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
        return {};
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
        return {};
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
        return {};
    }
    return std::unexpected(Error{"invalid_task_op", "unknown task op type"});
}

std::expected<void, Error> applyEffect(SessionState *state, const EffectOp &op, std::uint64_t seq) {
    if (op.phase == "intent") {
        if (state->effects.contains(op.key)) {
            return std::unexpected(Error{"invalid_op", "effect key already exists"});
        }
        EffectRecord record;
        record.key = op.key;
        record.cls = op.cls;
        record.kind = op.kind;
        record.hasIntent = true;
        record.args = op.hasArgs ? op.args : Json();
        record.intentAt = seq;
        state->effects.emplace(op.key, std::move(record));
        return {};
    }
    auto it = state->effects.find(op.key);
    if (it != state->effects.end() && it->second.result) {
        return std::unexpected(Error{"duplicate_effect_result", "effect result already recorded"});
    }
    EffectResult result;
    result.ok = op.ok;
    result.value = op.hasValue ? op.value : Json();
    result.error = op.error;
    result.uncertain = op.uncertain;
    result.at = seq;
    if (it == state->effects.end()) {
        EffectRecord record;
        record.key = op.key;
        record.cls = "pure";
        record.kind = "";
        record.hasIntent = false;
        record.result = std::move(result);
        state->effects.emplace(op.key, std::move(record));
    } else {
        it->second.result = std::move(result);
    }
    return {};
}

}  // namespace

std::expected<CommitInfo, Error> applyCommit(SessionState *state, std::uint64_t seq,
                                             const std::vector<Op> &ops) {
    if (seq == 0) return std::unexpected(Error{"invalid_op", "seq must be positive"});
    CommitInfo info;
    info.seq = seq;
    std::uint64_t entryCount = 0;
    std::uint64_t createCount = 0;
    std::uint64_t recipeCount = 0;
    for (const auto &op : ops) {
        std::expected<void, Error> result;
        std::visit(
            [&](const auto &value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, EntryOp>) {
                    result = applyEntry(state, value, seq, &entryCount, &info);
                } else if constexpr (std::is_same_v<T, DocOp>) {
                    result = applyDoc(state, value);
                } else if constexpr (std::is_same_v<T, TaskOp>) {
                    result = applyTask(state, value, seq, &createCount, &info);
                } else if constexpr (std::is_same_v<T, EffectOp>) {
                    result = applyEffect(state, value, seq);
                } else if constexpr (std::is_same_v<T, SignalOp>) {
                    state->signals[value.key] =
                        SignalRecord{value.key, value.name, value.version, value.value, seq};
                } else {
                    const std::string id = recipeId(seq, recipeCount++);
                    if (value.contextHead && !state->entries.contains(*value.contextHead)) {
                        result = std::unexpected(
                            Error{"invalid_op", "recipe contextHead does not exist"});
                    } else {
                        RecipeRecord record;
                        record.id = id;
                        record.seq = seq;
                        record.model = value.model;
                        record.provider = value.provider;
                        record.wire = value.wire;
                        record.effort = value.effort;
                        record.sections = value.sections;
                        record.tools = value.tools;
                        record.toolDeltas = value.toolDeltas;
                        record.cacheBreakpoints = value.cacheBreakpoints;
                        record.contextHead = value.contextHead;
                        record.registrySnapshot = value.registrySnapshot;
                        record.bodyHash = value.bodyHash;
                        record.url = value.url;
                        record.headers = value.headers;
                        state->recipes.emplace(id, std::move(record));
                        info.recipeId = id;
                    }
                }
            },
            op);
        if (!result) return std::unexpected(result.error());
    }
    state->seq = seq;
    return info;
}

std::expected<CommitInfo, Error> validateOps(const SessionState &state, std::uint64_t seq,
                                             const std::vector<Op> &ops) {
    SessionState scratch = state;
    return applyCommit(&scratch, seq, ops);
}

}  // namespace thinking::kernel
