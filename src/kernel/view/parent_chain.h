#pragma once

#include <expected>
#include <string_view>

#include "kernel/common/error.h"
#include "kernel/log/open.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

// 沿 meta.parent / forkedFrom 只读合并父链前缀（递归上限 16；父缺失 `parent_missing`）。
// composeEffectiveState 使用调用方已打开的本会话 state 作为自身部分（docs/tasks 只取自身）。
[[nodiscard]] std::expected<SessionState, Error> effectiveSessionState(
    const SessionStore &store, std::string_view sessionId);

[[nodiscard]] std::expected<SessionState, Error> composeEffectiveState(
    const SessionStore &store, std::string_view sessionId, const SessionState &ownState);

}  // namespace thinking::kernel
