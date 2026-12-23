#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/log/format.h"

namespace thinking::kernel {

struct MigrationResult {
    LogHeader header;
    std::vector<LogCommit> commits;
};

using MigratorFn = std::function<std::expected<MigrationResult, Error>(
    const LogHeader &header, const std::vector<LogCommit> &commits)>;

// 记录格式迁移链（N → N+1，纯函数作用于内存 records）。当前 format=1。
class MigratorRegistry {
public:
    static constexpr int kCurrentFormat = 1;

    [[nodiscard]] static MigratorRegistry &instance();

    void registerMigrator(int fromFormat, MigratorFn fn);
    void unregisterMigrator(int fromFormat);

    [[nodiscard]] std::expected<MigrationResult, Error> migrate(
        const LogHeader &header, std::vector<LogCommit> commits) const;

private:
    MigratorRegistry() = default;
    mutable std::mutex m_mutex;
    std::map<int, MigratorFn> m_migrators;
};

}  // namespace thinking::kernel
