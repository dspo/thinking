#pragma once

#include <cstdint>
#include <expected>
#include <string>

#include "kernel/commit/ops.h"
#include "kernel/common/error.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

struct TaskApplyResult {
    std::string createdId;
};

// 应用单个 task op（CAS 校验 + 状态迁移）；create 序号由调用方按 commit 内 create 顺序维护。
[[nodiscard]] std::expected<TaskApplyResult, Error> applyTaskOp(SessionState *state,
                                                                const TaskOp &op,
                                                                std::uint64_t seq);

[[nodiscard]] bool isValidWaitingOnToken(std::string_view token);

// 运行中任务崩溃恢复：派生状态视为待运行（不写日志）。
[[nodiscard]] bool isRecoveredRunning(const TaskRecord &task, bool inFlight);

}  // namespace thinking::kernel
