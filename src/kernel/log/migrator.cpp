#include "kernel/log/migrator.h"

#include <utility>

namespace thinking::kernel {

MigratorRegistry &MigratorRegistry::instance() {
    static MigratorRegistry registry;
    return registry;
}

void MigratorRegistry::registerMigrator(int fromFormat, MigratorFn fn) {
    std::scoped_lock lock(m_mutex);
    m_migrators.insert_or_assign(fromFormat, std::move(fn));
}

void MigratorRegistry::unregisterMigrator(int fromFormat) {
    std::scoped_lock lock(m_mutex);
    m_migrators.erase(fromFormat);
}

std::expected<MigrationResult, Error> MigratorRegistry::migrate(
    const LogHeader &header, std::vector<LogCommit> commits) const {
    LogHeader current = header;
    std::vector<LogCommit> currentCommits = std::move(commits);
    if (current.format < 0) {
        return std::unexpected(Error{"log_corrupt", "negative format version"});
    }
    if (current.format > kCurrentFormat) {
        return std::unexpected(Error{"unsupported_format", "future log format"});
    }
    int steps = 0;
    while (current.format != kCurrentFormat) {
        if (++steps > 64) {
            return std::unexpected(Error{"migration_failed", "migration chain too long"});
        }
        MigratorFn fn;
        {
            std::scoped_lock lock(m_mutex);
            const auto it = m_migrators.find(current.format);
            if (it == m_migrators.end()) {
                return std::unexpected(Error{"unsupported_format", "no migrator for log format"});
            }
            fn = it->second;
        }
        auto migrated = fn(current, currentCommits);
        if (!migrated) return std::unexpected(migrated.error());
        if (migrated->header.format != current.format + 1) {
            return std::unexpected(
                Error{"migration_failed", "migrator did not advance format by one"});
        }
        current = migrated->header;
        currentCommits = std::move(migrated->commits);
    }
    return MigrationResult{std::move(current), std::move(currentCommits)};
}

}  // namespace thinking::kernel
