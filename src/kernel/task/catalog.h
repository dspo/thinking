#pragma once

#include <algorithm>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"

namespace thinking::kernel {

struct TaskDefMeta {
    std::string name;
    std::string version;
    std::vector<std::string> phases;
    std::string extensionName;
};

// 内核只查询定义元数据；具体运行由 runtime/扩展提供。
class TaskCatalog {
public:
    virtual ~TaskCatalog() = default;

    [[nodiscard]] virtual std::optional<TaskDefMeta> find(std::string_view name,
                                                          std::string_view version) const = 0;

    [[nodiscard]] virtual std::optional<TaskDefMeta> findLatest(std::string_view name) const {
        (void)name;
        return std::nullopt;
    }

    [[nodiscard]] virtual std::expected<std::optional<Json>, Error> migrate(
        std::string_view name, std::string_view fromVersion, std::string_view toVersion,
        const Json *checkpoint) const {
        (void)name;
        (void)fromVersion;
        (void)toVersion;
        (void)checkpoint;
        return std::optional<Json>{};
    }
};

[[nodiscard]] inline bool phaseExists(const TaskDefMeta &meta, std::string_view phase) {
    return std::ranges::any_of(
        meta.phases, [phase](const std::string &candidate) { return candidate == phase; });
}

}  // namespace thinking::kernel
