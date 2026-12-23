#pragma once

#include <expected>
#include <string>
#include <string_view>

#include "kernel/common/error.h"
#include "kernel/state/state.h"

namespace thinking {

enum class ExportFormat {
    Markdown,
    Jsonl,
};

// 会话只读导出：纯函数作用于 fold 结果，不写盘/不改状态。
// Markdown：人类可读转录（按 entryOrder）；JSONL：自有 schema v1 逐行。
[[nodiscard]] std::expected<std::string, kernel::Error> exportMarkdown(
    const kernel::SessionState &state, std::string_view sessionId);

[[nodiscard]] std::expected<std::string, kernel::Error> exportJsonl(
    const kernel::SessionState &state, std::string_view sessionId);

[[nodiscard]] std::expected<std::string, kernel::Error> exportTranscript(
    const kernel::SessionState &state, std::string_view sessionId, ExportFormat format);

}  // namespace thinking
