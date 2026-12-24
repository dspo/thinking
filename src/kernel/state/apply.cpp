#include "kernel/state/apply.h"

#include <type_traits>
#include <utility>

#include "kernel/common/ids.h"
#include "kernel/task/transition.h"

namespace thinking::kernel {

namespace {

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

std::expected<void, Error> applyDocPatchOp(SessionState *state, const DocPatchOp &op) {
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
    if (it == state->docs.end() || it->second.v != op.v) {
        return std::unexpected(Error{"doc_version_unsupported", "doc patch without matching doc"});
    }
    auto patched = applyDocPatch(it->second.value, op.patch);
    if (!patched) return std::unexpected(patched.error());
    it->second.value = std::move(*patched);
    return {};
}

std::expected<void, Error> applyTask(SessionState *state, const TaskOp &op, std::uint64_t seq,
                                     std::uint64_t *createCount, CommitInfo *info) {
    std::string derived;
    if (op.type == "create") {
        derived = taskId(seq, (*createCount)++);
        if (op.id != derived) {
            return std::unexpected(Error{"invalid_task_op", "create id not derived"});
        }
    }
    auto applied = applyTaskOp(state, op, seq);
    if (!applied) return std::unexpected(applied.error());
    if (op.type == "create") info->taskIds.push_back(op.id);
    const auto taskIt = state->tasks.find(op.id);
    if (taskIt != state->tasks.end() &&
        (taskIt->second.status == "done" || taskIt->second.status == "failed")) {
        // Task-scoped effect journal retires with the terminal task; results are already
        // represented by transcript entries / task outcome.
        const std::string prefix = op.id + ":";
        std::erase_if(state->effects,
                      [&prefix](const auto &item) { return item.first.starts_with(prefix); });
    }
    return {};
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
                } else if constexpr (std::is_same_v<T, DocPatchOp>) {
                    result = applyDocPatchOp(state, value);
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
