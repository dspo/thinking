#pragma once

#include <expected>
#include <optional>
#include <string_view>

#include "kernel/common/error.h"
#include "kernel/log/open.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

// 沿 meta.parent / forkedFrom 只读合并父链前缀（递归上限 16；父缺失 `parent_missing`）。
// composeEffectiveState 使用调用方已打开的本会话 state 作为自身部分（docs/tasks 只取自身）。
// 无父链时返回 nullopt，调用方直接复用 ownState，避免复制整份状态（大 effects/entries）。
[[nodiscard]] std::expected<SessionState, Error> effectiveSessionState(const SessionStore &store,
                                                                       std::string_view sessionId);

[[nodiscard]] std::expected<std::optional<SessionState>, Error> composeEffectiveState(
    const SessionStore &store, std::string_view sessionId, const SessionState &ownState);

}  // namespace thinking::kernel
