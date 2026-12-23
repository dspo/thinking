#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

struct LivePatchDelta {
    std::string target;
    std::string append;
};

struct LivePatchReplace {
    std::string target;
    Json value;
};

struct LivePatchMessage {
    std::string session;
    std::string runId;
    std::uint64_t seq = 0;
    std::vector<LivePatchDelta> deltas;
    std::vector<LivePatchReplace> replace;
};

[[nodiscard]] bool isValidLiveTarget(std::string_view target);
[[nodiscard]] Json livePatchToJson(const LivePatchMessage &message);
[[nodiscard]] std::expected<LivePatchMessage, Error> parseLivePatch(const Json &json);

// 视图/条目/任务 JSON 形状（与状态快照中条目/任务字段一致）。
[[nodiscard]] Json entryViewJson(const Entry &entry);
[[nodiscard]] Json taskViewJson(const TaskRecord &task);
[[nodiscard]] Json wakeViewJson(bool active, const std::optional<std::int64_t> &at);

}  // namespace thinking::kernel
