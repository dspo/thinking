#pragma once

#include <expected>
#include <optional>
#include <string>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

struct ProjectedEntry {
    std::string entryId;
    std::string kind;
    Json body;
    bool synthetic = false;
    std::optional<std::string> replacementText;
};

struct AppliedContextEdit {
    std::string editEntryId;
    std::string target;
    bool omitted = false;
    std::optional<std::string> replacementText;
};

struct ProjectionCompaction {
    std::string entryId;
    std::string summary;
    std::string headEntryId;
};

struct Projection {
    std::vector<ProjectedEntry> entries;
    std::vector<AppliedContextEdit> appliedEdits;
    std::optional<ProjectionCompaction> compaction;
};

struct ToolDeltaBlock {
    std::string entryId;
    std::string blockType;  // tool_addition | tool_removal
    Json block;
};

// 纯函数：从 head 沿 parent 回溯 → reset 截断 → 最新 compaction 摘要替换 → 顺序应用
// context_edit → 排除 custom/usage/context_edit/compaction 元数据条目。
[[nodiscard]] std::expected<Projection, Error> activeTranscript(
    const SessionState &state, std::optional<std::string> head = std::nullopt);

// 收集投影中按时间顺序出现的 tool_addition/tool_removal 块（append-only delta 位置）。
[[nodiscard]] std::vector<ToolDeltaBlock> collectToolDeltas(const Projection &projection);

}  // namespace thinking::kernel
