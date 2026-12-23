#pragma once

#include <cstdint>
#include <expected>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/error.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

// 将一批已解析 op 顺序应用到 state（纯函数式：调用方提供副本以原子回滚）。
[[nodiscard]] std::expected<CommitInfo, Error> applyCommit(SessionState *state, std::uint64_t seq,
                                                           const std::vector<Op> &ops);

// 校验 op 批是否能原子应用到 state 的副本上（失败不修改 state）。
[[nodiscard]] std::expected<CommitInfo, Error> validateOps(const SessionState &state,
                                                           std::uint64_t seq,
                                                           const std::vector<Op> &ops);

}  // namespace thinking::kernel
