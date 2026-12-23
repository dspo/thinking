#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "kernel/state/state.h"
#include "kernel/task/catalog.h"

namespace thinking::kernel {

struct StepRequest {
    std::string taskId;
    std::string name;
    std::string version;
    std::string phase;
    std::string sessionId;
    int attempt = 0;
    std::optional<Json> checkpoint;
};

enum class OutcomeKind { Done, Failed, Waiting, Sleeping, Yield };

struct Outcome {
    OutcomeKind kind = OutcomeKind::Done;
    std::optional<Json> result;
    std::string error;
    std::optional<Json> checkpoint;
    std::vector<std::string> waitingOn;
    std::int64_t until = 0;
    std::string nextPhase;
    std::vector<Op> draftOps;
    std::vector<EffectOp> effectResults;
};

[[nodiscard]] std::optional<StepRequest> stepRequestFor(const SessionState &state,
                                                        std::string_view sessionId,
                                                        std::string_view taskId);

// 版本闸门：定义缺失时尝试 catalog 迁移路径，返回待提交的 upgrade op 或明确错误。
[[nodiscard]] std::expected<std::optional<TaskOp>, Error> resolveTaskVersion(
    const SessionState &state, const TaskCatalog &catalog, std::string_view taskId);

// Outcome → 待提交 op 批（顺序固定：draftOps → effect results → task op）。
[[nodiscard]] std::expected<std::vector<Op>, Error> applyOutcome(const SessionState &state,
                                                                 const TaskCatalog &catalog,
                                                                 std::string_view taskId,
                                                                 int attempt,
                                                                 const Outcome &outcome);

}  // namespace thinking::kernel
