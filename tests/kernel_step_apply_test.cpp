#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/state/apply.h"
#include "kernel/task/catalog.h"
#include "kernel/task/step.h"

using thinking::kernel::applyCommit;
using thinking::kernel::applyOutcome;
using thinking::kernel::arrayOf;
using thinking::kernel::canonical;
using thinking::kernel::DocOp;
using thinking::kernel::EffectOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::opsToJson;
using thinking::kernel::Outcome;
using thinking::kernel::OutcomeKind;
using thinking::kernel::phaseExists;
using thinking::kernel::resolveTaskVersion;
using thinking::kernel::SessionState;
using thinking::kernel::SignalOp;
using thinking::kernel::StepRequest;
using thinking::kernel::stepRequestFor;
using thinking::kernel::TaskCatalog;
using thinking::kernel::TaskDefMeta;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

class FakeCatalog : public TaskCatalog {
public:
    FakeCatalog() {
        TaskDefMeta meta;
        meta.name = "generation";
        meta.version = "1.0.0";
        meta.phases = {"prepare", "request", "tools"};
        meta.extensionName = "generation";
        m_defs.emplace("generation@1.0.0", meta);
        TaskDefMeta newer = meta;
        newer.version = "1.1.0";
        newer.phases = {"prepare", "request", "tools", "extra"};
        m_latest.emplace("generation", newer);
    }

    std::optional<TaskDefMeta> find(std::string_view name,
                                    std::string_view version) const override {
        const auto it = m_defs.find(std::string(name) + "@" + std::string(version));
        if (it == m_defs.end()) return std::nullopt;
        return it->second;
    }

    std::optional<TaskDefMeta> findLatest(std::string_view name) const override {
        const auto it = m_latest.find(std::string(name));
        if (it == m_latest.end()) return std::nullopt;
        return it->second;
    }

    std::expected<std::optional<Json>, Error> migrate(std::string_view name, std::string_view from,
                                                      std::string_view to,
                                                      const Json *checkpoint) const override {
        ++migrateCalls;
        lastName = std::string(name);
        lastFrom = std::string(from);
        lastTo = std::string(to);
        lastCheckpoint = checkpoint ? *checkpoint : Json();
        if (checkpoint && checkpoint->find("migratable") &&
            checkpoint->find("migratable")->isBool() && checkpoint->find("migratable")->asBool()) {
            return std::optional<Json>{objectOf({{"migrated", Json(true)}, {"extra", Json(1)}})};
        }
        return std::optional<Json>{};
    }

    void removeBaseDef() { m_defs.clear(); }
    void clearAll() {
        m_defs.clear();
        m_latest.clear();
    }

    mutable int migrateCalls = 0;
    mutable std::string lastName;
    mutable std::string lastFrom;
    mutable std::string lastTo;
    mutable Json lastCheckpoint;

private:
    std::map<std::string, TaskDefMeta> m_defs;
    std::map<std::string, TaskDefMeta> m_latest;
};

static SessionState makeRunningState(const std::string &version = "1.0.0") {
    SessionState state;
    TaskOp create;
    create.type = "create";
    create.id = taskId(1, 0);
    create.name = "generation";
    create.version = version;
    create.phase = "prepare";
    create.checkpoint = objectOf({{"step", Json(0)}, {"migratable", Json(true)}});
    check(applyCommit(&state, 1, {Op{create}}).has_value(), "step.setup.create");
    TaskOp start;
    start.type = "start";
    start.id = taskId(1, 0);
    check(applyCommit(&state, 2, {Op{start}}).has_value(), "step.setup.start");
    return state;
}

static void checkLastTask(const std::vector<Op> &ops, const std::string &type, const char *name) {
    bool ok = !ops.empty() && std::holds_alternative<TaskOp>(ops.back());
    if (ok) {
        const auto &taskOp = std::get<TaskOp>(ops.back());
        ok = taskOp.type == type && taskOp.id == "t-1-0";
    }
    check(ok, name);
}

static void testOutcomeBatches() {
    FakeCatalog catalog;
    SessionState state = makeRunningState();

    {
        Outcome outcome;
        outcome.kind = OutcomeKind::Done;
        outcome.result = objectOf({{"text", Json("done")}});
        EntryOp entry;
        entry.kind = "custom";
        entry.body = objectOf({{"customType", Json("draft")}});
        outcome.draftOps.emplace_back(entry);
        EffectOp effect;
        effect.phase = "result";
        effect.key = "t-1-0:prepare:0";
        effect.ok = true;
        effect.hasValue = true;
        effect.value = objectOf({{"v", Json(1)}});
        outcome.effectResults.push_back(effect);
        auto ops = applyOutcome(state, catalog, "t-1-0", 1, outcome);
        check(ops.has_value() && ops->size() == 3, "step.done.batch_size");
        if (ops) {
            check(std::holds_alternative<EntryOp>((*ops)[0]) &&
                      std::holds_alternative<EffectOp>((*ops)[1]) &&
                      std::holds_alternative<TaskOp>((*ops)[2]),
                  "step.done.fixed_order");
            checkLastTask(*ops, "done", "step.done.task_op");
            const auto &taskOp = std::get<TaskOp>((*ops)[2]);
            check(taskOp.result.has_value() &&
                      canonical(*taskOp.result) == canonical(*outcome.result),
                  "step.done.result_carried");
        }
    }
    {
        SessionState withChild = state;
        TaskOp childCreate;
        childCreate.type = "create";
        childCreate.id = taskId(3, 0);
        childCreate.name = "tool";
        childCreate.version = "1.0.0";
        childCreate.phase = "run";
        childCreate.owner = "t-1-0";
        check(applyCommit(&withChild, 3, {Op{childCreate}}).has_value(), "step.done.child_setup");
        Outcome outcome;
        outcome.kind = OutcomeKind::Done;
        outcome.result = Json(1);
        auto ops = applyOutcome(withChild, catalog, "t-1-0", 1, outcome);
        check(ops.has_value(), "step.done.with_child.ok");
        if (ops) checkLastTask(*ops, "completing", "step.done.with_child_completing");
    }
    {
        Outcome outcome;
        outcome.kind = OutcomeKind::Failed;
        outcome.error = "boom";
        auto ops = applyOutcome(state, catalog, "t-1-0", 1, outcome);
        check(ops.has_value(), "step.failed.ok");
        if (ops) {
            checkLastTask(*ops, "fail", "step.failed.task_op");
            const auto &taskOp = std::get<TaskOp>(ops->back());
            check(taskOp.error == "boom" && taskOp.errorKind == "failed",
                  "step.failed.error_fields");
        }
    }
    {
        Outcome outcome;
        outcome.kind = OutcomeKind::Waiting;
        outcome.waitingOn = {"signal:approval:abc", "task:t-3-0"};
        outcome.checkpoint = objectOf({{"n", Json(5)}});
        outcome.nextPhase = "tools";
        auto ops = applyOutcome(state, catalog, "t-1-0", 1, outcome);
        check(ops.has_value() && ops->size() == 1, "step.waiting.batch");
        if (ops) {
            checkLastTask(*ops, "wait", "step.waiting.task_op");
            const auto &taskOp = std::get<TaskOp>(ops->back());
            check(taskOp.waitingOn.size() == 2 && taskOp.phase == "tools" &&
                      taskOp.checkpoint.has_value(),
                  "step.waiting.fields");
        }
        Outcome bad = outcome;
        bad.waitingOn.clear();
        auto empty = applyOutcome(state, catalog, "t-1-0", 1, bad);
        check(!empty.has_value() && empty.error().code == "invalid_step_outcome",
              "step.waiting.empty_rejected");
        bad = outcome;
        bad.waitingOn = {"bogus:token"};
        auto badToken = applyOutcome(state, catalog, "t-1-0", 1, bad);
        check(!badToken.has_value() && badToken.error().code == "invalid_step_outcome",
              "step.waiting.bad_token_rejected");
    }
    {
        Outcome outcome;
        outcome.kind = OutcomeKind::Sleeping;
        outcome.until = 1700000123000LL;
        outcome.checkpoint = Json(42);
        outcome.nextPhase = "request";
        auto ops = applyOutcome(state, catalog, "t-1-0", 1, outcome);
        check(ops.has_value(), "step.sleeping.ok");
        if (ops) {
            checkLastTask(*ops, "sleep", "step.sleeping.task_op");
            const auto &taskOp = std::get<TaskOp>(ops->back());
            check(taskOp.until == 1700000123000LL && taskOp.phase == "request" &&
                      taskOp.checkpoint.has_value(),
                  "step.sleeping.fields");
        }
    }
    {
        Outcome outcome;
        outcome.kind = OutcomeKind::Yield;
        outcome.checkpoint = objectOf({{"c", Json(1)}});
        outcome.nextPhase = "request";
        auto ops = applyOutcome(state, catalog, "t-1-0", 1, outcome);
        check(ops.has_value(), "step.yield.ok");
        if (ops) {
            checkLastTask(*ops, "requeue", "step.yield.task_op");
            const auto &taskOp = std::get<TaskOp>(ops->back());
            check(taskOp.phase == "request" && taskOp.checkpoint.has_value(), "step.yield.fields");
        }
        outcome.nextPhase = "bogus";
        auto badPhase = applyOutcome(state, catalog, "t-1-0", 1, outcome);
        check(!badPhase.has_value() && badPhase.error().code == "invalid_step_outcome",
              "step.yield.bad_phase_rejected");
    }
    {
        Outcome outcome;
        outcome.kind = OutcomeKind::Done;
        auto stale = applyOutcome(state, catalog, "t-1-0", 0, outcome);
        check(!stale.has_value() && stale.error().code == "stale_attempt",
              "step.stale_attempt_rejected");
        auto missing = applyOutcome(state, catalog, "t-9-0", 1, outcome);
        check(!missing.has_value() && missing.error().code == "task_not_found",
              "step.missing_task_rejected");
        FakeCatalog emptyCatalog;
        emptyCatalog.removeBaseDef();
        auto missingDef = applyOutcome(state, emptyCatalog, "t-1-0", 1, outcome);
        check(!missingDef.has_value() && missingDef.error().code == "definition_version_mismatch",
              "step.missing_definition_rejected");
    }
    {
        const auto request = stepRequestFor(state, "session-1", "t-1-0");
        check(request.has_value() && request->taskId == "t-1-0" && request->name == "generation" &&
                  request->version == "1.0.0" && request->phase == "prepare" &&
                  request->sessionId == "session-1" && request->attempt == 1 &&
                  request->checkpoint.has_value(),
              "step.request_shape");
        check(!stepRequestFor(state, "session-1", "nope").has_value(), "step.request_missing");
    }
}

static void testVersionGateAndUpgrade() {
    FakeCatalog catalog;
    SessionState pending;
    TaskOp create;
    create.type = "create";
    create.id = taskId(1, 0);
    create.name = "generation";
    create.version = "1.0.0";
    create.phase = "prepare";
    create.checkpoint = objectOf({{"migratable", Json(true)}});
    check(applyCommit(&pending, 1, {Op{create}}).has_value(), "step.gate.setup");
    auto upgrade = resolveTaskVersion(pending, catalog, "t-1-0");
    check(upgrade.has_value() && !upgrade->has_value(), "step.gate.current_version_no_op");
    check(catalog.migrateCalls == 0, "step.gate.current_no_migrate");

    FakeCatalog newer;
    newer.removeBaseDef();
    auto op = resolveTaskVersion(pending, newer, "t-1-0");
    check(op.has_value() && op->has_value() && (*op)->type == "upgrade" &&
              (*op)->version == "1.1.0" && (*op)->checkpoint.has_value(),
          "step.gate.migration_returns_upgrade_op");
    check(newer.migrateCalls == 1 && newer.lastName == "generation" && newer.lastFrom == "1.0.0" &&
              newer.lastTo == "1.1.0",
          "step.gate.migrate_callback_args");
    if (op && *op) {
        auto applied = applyCommit(&pending, 2, {Op{**op}});
        check(applied.has_value() && pending.tasks.at("t-1-0").version == "1.1.0" &&
                  pending.tasks.at("t-1-0").checkpoint.has_value(),
              "step.gate.upgrade_applied");
    }

    SessionState unmigratable = pending;
    unmigratable.tasks.at("t-1-0").version = "1.0.0";
    unmigratable.tasks.at("t-1-0").checkpoint = objectOf({{"migratable", Json(false)}});
    auto noPath = resolveTaskVersion(unmigratable, newer, "t-1-0");
    check(!noPath.has_value() && noPath.error().code == "definition_version_mismatch",
          "step.gate.no_migration_path_rejected");
    FakeCatalog unknown;
    unknown.clearAll();
    auto unknownTask = resolveTaskVersion(unmigratable, unknown, "t-1-0");
    check(!unknownTask.has_value() && unknownTask.error().code == "definition_version_mismatch",
          "step.gate.unknown_definition_rejected");
}

int main() {
    testOutcomeBatches();
    testVersionGateAndUpgrade();
    return g_fail == 0 ? 0 : 1;
}
