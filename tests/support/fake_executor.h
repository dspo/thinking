#pragma once

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/effect/journal.h"
#include "kernel/state/apply.h"
#include "kernel/state/state.h"
#include "kernel/task/catalog.h"
#include "kernel/task/scheduler.h"
#include "kernel/task/step.h"

namespace thinking::test {

class FakeTaskCatalog : public thinking::kernel::TaskCatalog {
public:
    FakeTaskCatalog();

    void addTask(const std::string &name, const std::string &version,
                 const std::vector<std::string> &phases);

    [[nodiscard]] std::optional<thinking::kernel::TaskDefMeta> find(
        std::string_view name, std::string_view version) const override;
    [[nodiscard]] std::optional<thinking::kernel::TaskDefMeta> findLatest(
        std::string_view name) const override;
    [[nodiscard]] std::expected<std::optional<thinking::kernel::Json>, thinking::kernel::Error>
    migrate(std::string_view name, std::string_view fromVersion, std::string_view toVersion,
            const thinking::kernel::Json *checkpoint) const override;

private:
    std::map<std::string, thinking::kernel::TaskDefMeta> m_defs;
    std::map<std::string, thinking::kernel::TaskDefMeta> m_latest;
};

class FakeExecutor {
public:
    FakeExecutor(thinking::kernel::SessionState *state, const FakeTaskCatalog *catalog);

    [[nodiscard]] std::expected<void, thinking::kernel::Error> commitOps(
        std::vector<thinking::kernel::Op> ops);
    [[nodiscard]] std::expected<std::vector<thinking::kernel::StepRequest>, thinking::kernel::Error>
    pump(thinking::kernel::Scheduler &scheduler, std::int64_t nowMs);
    [[nodiscard]] std::expected<void, thinking::kernel::Error> completeStep(
        const thinking::kernel::StepRequest &request, const thinking::kernel::Outcome &outcome,
        thinking::kernel::Scheduler &scheduler);
    [[nodiscard]] const FakeTaskCatalog &catalog() const { return *m_catalog; }

private:
    thinking::kernel::SessionState *m_state;
    const FakeTaskCatalog *m_catalog;
};

}  // namespace thinking::test
