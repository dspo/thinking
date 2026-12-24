#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

#include "kernel/common/json.h"

namespace thinking::kernel {

struct DocRecord {
    int v = 1;
    Json value = Json::object();
};

enum class DocHistory { Latest, Rewindable };

// latest：只保留当前值（checkpoint 后尾部 delta 可回收为 current JSON）；
// rewindable：保留 base+delta 历史。
[[nodiscard]] inline DocHistory docHistoryOf(std::string_view name) {
    if (name == "live" || name == "usage" || name == "inbox" || name == "routes" ||
        name == "prompt" || name == "approvals" || name == "textfile") {
        return DocHistory::Latest;
    }
    return DocHistory::Rewindable;
}

// 内核核心文档名（v1）；扩展私有文档以 x.<ext>. 开头。
inline constexpr std::array<std::string_view, 10> kCoreDocNames = {
    "meta", "agent", "live", "inbox", "usage", "approvals", "prompt", "textfile", "routes", "todo",
};

[[nodiscard]] inline bool isCoreDocName(std::string_view name) {
    return std::ranges::any_of(kCoreDocNames,
                               [name](std::string_view candidate) { return name == candidate; });
}

}  // namespace thinking::kernel
