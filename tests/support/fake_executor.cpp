#include "fake_executor.h"

#include <utility>

namespace thinking::test {

using thinking::kernel::applyCommit;
using thinking::kernel::applyOutcome;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::Op;
using thinking::kernel::Outcome;
using thinking::kernel::Scheduler;
using thinking::kernel::SessionState;
using thinking::kernel::StepRequest;
using thinking::kernel::TaskDefMeta;

FakeTaskCatalog::FakeTaskCatalog() {
    addTask("generation", "1.0.0", {"prepare", "request", "tools", "run"});
    addTask("tool", "1.0.0", {"run"});
    addTask("compact", "1.0.0", {"run"});
}

void FakeTaskCatalog::addTask(const std::string &name, const std::string &version,
                              const std::vector<std::string> &phases) {
    TaskDefMeta meta;
    meta.name = name;
    meta.version = version;
    meta.phases = phases;
    meta.extensionName = name;
    m_defs[name + "@" + version] = meta;
    const auto it = m_latest.find(name);
    if (it == m_latest.end() || version > it->second.version) m_latest[name] = meta;
}

std::optional<TaskDefMeta> FakeTaskCatalog::find(std::string_view name,
                                                 std::string_view version) const {
    const auto it = m_defs.find(std::string(name) + "@" + std::string(version));
    if (it == m_defs.end()) return std::nullopt;
    return it->second;
}

std::optional<TaskDefMeta> FakeTaskCatalog::findLatest(std::string_view name) const {
    const auto it = m_latest.find(std::string(name));
    if (it == m_latest.end()) return std::nullopt;
    return it->second;
}

std::expected<std::optional<Json>, Error> FakeTaskCatalog::migrate(std::string_view name,
                                                                   std::string_view fromVersion,
                                                                   std::string_view toVersion,
                                                                   const Json *checkpoint) const {
    (void)name;
    (void)fromVersion;
    (void)toVersion;
    if (checkpoint && checkpoint->isObject() && checkpoint->find("migratable") &&
        checkpoint->find("migratable")->isBool() && checkpoint->find("migratable")->asBool()) {
        return std::optional<Json>{*checkpoint};
    }
    return std::optional<Json>{};
}

FakeExecutor::FakeExecutor(SessionState *state, const FakeTaskCatalog *catalog)
    : m_state(state), m_catalog(catalog) {}

std::expected<void, Error> FakeExecutor::commitOps(std::vector<Op> ops) {
    auto applied = applyCommit(m_state, m_state->seq + 1, ops);
    if (!applied) return std::unexpected(applied.error());
    return {};
}

std::expected<std::vector<StepRequest>, Error> FakeExecutor::pump(Scheduler &scheduler,
                                                                  std::int64_t nowMs) {
    return scheduler.pump(nowMs);
}

std::expected<void, Error> FakeExecutor::completeStep(const StepRequest &request,
                                                      const Outcome &outcome,
                                                      Scheduler &scheduler) {
    auto ops = applyOutcome(*m_state, *m_catalog, request.taskId, request.attempt, outcome);
    if (!ops) return std::unexpected(ops.error());
    auto committed = commitOps(std::move(*ops));
    if (!committed) return std::unexpected(committed.error());
    scheduler.markCompleted(request.taskId, request.attempt);
    return {};
}

}  // namespace thinking::test
