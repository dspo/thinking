#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "kernel/common/error.h"
#include "kernel/log/open.h"

namespace thinking {

using Session = kernel::Session;
using SessionStore = kernel::SessionStore;
using LogConfig = kernel::LogConfig;
using SnapshotConfig = kernel::SnapshotConfig;

// 新建 fork 会话：新目录 header + commit#1 meta（parent/forkedFrom，复制
// title/cwd/writableRoots/accessMode/approvalMode）；不复制 entries/docs/tasks；
// 递归深度上限 16（parent_chain_too_deep），父会话缺失 parent_missing。
[[nodiscard]] std::expected<std::string, kernel::Error> forkSession(
    const kernel::SessionStore &store, std::string_view parentSessionId,
    std::optional<std::string_view> atEntryId, std::int64_t nowMs,
    std::optional<std::string_view> newSessionId = std::nullopt);

}  // namespace thinking
