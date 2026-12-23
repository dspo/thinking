#include <cstdio>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/effect/journal.h"
#include "kernel/state/fold.h"
#include "kernel/task/abort.h"
#include "kernel/task/scheduler.h"
#include "support/fake_executor.h"

using thinking::kernel::AbortCoordinator;
using thinking::kernel::canonicalState;
using thinking::kernel::deserializeState;
using thinking::kernel::EffectCallOptions;
using thinking::kernel::EffectExecution;
using thinking::kernel::EffectJournal;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::Outcome;
using thinking::kernel::OutcomeKind;
using thinking::kernel::ReplayClass;
using thinking::kernel::Scheduler;
using thinking::kernel::SchedulerOptions;
using thinking::kernel::SessionState;
using thinking::kernel::stateHash;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;
using thinking::kernel::wakeState;
using thinking::test::FakeExecutor;
using thinking::test::FakeTaskCatalog;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string createTask(SessionState &state, const std::string &owner = "") {
    const std::uint64_t seq = state.seq + 1;
    TaskOp create;
    create.type = "create";
    create.id = taskId(seq, 0);
    create.name = "generation";
    create.version = "1.0.0";
    create.phase = "run";
    if (!owner.empty()) create.owner = owner;
    auto applied = thinking::kernel::applyCommit(&state, seq, {Op{create}});
    check(applied.has_value(), "property.create_task");
    return create.id;
}

static void checkInvariants(const SessionState &state, const char *stepName) {
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        if (task.status == "done") {
            for (const auto &[childId, child] : state.tasks) {
                if (child.owner && *child.owner == task.id) {
                    check(child.status == "done" || child.status == "failed",
                          "property.done_task_owned_children_terminal");
                }
            }
        }
    }
    auto wake = wakeState(state);
    bool anyActive = false;
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        if (task.status == "pending" || task.status == "running") anyActive = true;
    }
    if (anyActive) {
        check(wake.active && !wake.at, "property.wake_active_when_pending_running");
    }
    if (!wake.active) {
        std::optional<std::int64_t> minUntil;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.status == "sleeping" && task.until && (!minUntil || *task.until < *minUntil)) {
                minUntil = task.until;
            }
        }
        check(wake.at == minUntil, "property.wake_at_min_sleep_until");
    }
    auto text = canonicalState(state);
    auto round = deserializeState(text);
    check(round.has_value() && canonicalState(*round) == text &&
              stateHash(*round) == stateHash(state),
          "property.serialization_roundtrip");
    (void)stepName;
}

static void testRandomStateGraph() {
    SessionState state;
    FakeTaskCatalog catalog;
    FakeExecutor executor(&state, &catalog);
    Scheduler scheduler(
        &state, [&executor](std::vector<Op> ops) { return executor.commitOps(std::move(ops)); },
        SchedulerOptions{4, "session-property"});
    std::seed_seq seed{98765U};
    std::mt19937 rng(seed);
    std::int64_t nowMs = 1000;
    std::map<std::string, int> effectResults;
    int nextEffect = 0;
    int aborts = 0;

    for (int i = 0; i < 80; ++i) {
        const int action = static_cast<int>(rng() % 10U);
        if (action <= 2) {
            // create root or owned by an active existing task
            std::vector<std::string> activeOwners;
            for (const auto &[id, task] : state.tasks) {
                if (task.status != "done" && task.status != "failed") activeOwners.push_back(id);
            }
            std::string owner;
            if (!activeOwners.empty() && (rng() % 3U) == 0) {
                owner = activeOwners[rng() % activeOwners.size()];
            }
            createTask(state, owner);
        } else if (action <= 4) {
            nowMs += static_cast<std::int64_t>(rng() % 300U);
            auto pumped = executor.pump(scheduler, nowMs);
            check(pumped.has_value(), "property.pump_ok");
            if (!pumped) break;
            for (const auto &request : *pumped) {
                Outcome outcome;
                const int kind = static_cast<int>(rng() % 5U);
                if (kind == 0) {
                    outcome.kind = OutcomeKind::Done;
                    outcome.result = objectOf({{"i", Json(i)}});
                } else if (kind == 1) {
                    outcome.kind = OutcomeKind::Yield;
                    outcome.nextPhase = "run";
                    outcome.checkpoint = objectOf({{"i", Json(i)}});
                    thinking::kernel::EntryOp draft;
                    draft.kind = "custom";
                    draft.body = objectOf({{"customType", Json("yield-draft")}, {"i", Json(i)}});
                    outcome.draftOps.emplace_back(draft);
                } else if (kind == 2) {
                    outcome.kind = OutcomeKind::Waiting;
                    outcome.waitingOn = {"signal:sig"};
                    outcome.nextPhase = "run";
                    outcome.checkpoint = objectOf({{"i", Json(i)}});
                } else if (kind == 3) {
                    outcome.kind = OutcomeKind::Sleeping;
                    outcome.until = nowMs + 200;
                    outcome.nextPhase = "run";
                } else {
                    outcome.kind = OutcomeKind::Failed;
                    outcome.error = "fake-failure";
                }
                auto completed = executor.completeStep(request, outcome, scheduler);
                check(completed.has_value(), "property.complete_step_ok");
                if (completed) checkInvariants(state, "complete");
            }
        } else if (action == 5) {
            thinking::kernel::SignalOp signal;
            signal.key = "sig";
            signal.name = "sig";
            signal.version = 1;
            signal.value = Json(i);
            check(executor.commitOps({Op{signal}}).has_value(), "property.signal_ok");
        } else if (action == 6) {
            // random abort of a task that is not already terminal
            std::vector<std::string> alive;
            for (const auto &[id, task] : state.tasks) {
                if (task.status != "done" && task.status != "failed") alive.push_back(id);
            }
            if (!alive.empty()) {
                const std::string &target = alive[rng() % alive.size()];
                AbortCoordinator coordinator(
                    &state,
                    [&executor](std::vector<Op> ops) { return executor.commitOps(std::move(ops)); },
                    [](std::string_view, int, std::function<void()> settled) { settled(); });
                auto aborted = coordinator.requestAbort(target);
                if (aborted) ++aborts;
                check(aborted.has_value(), "property.abort_ok");
                checkInvariants(state, "abort");
            }
        } else {
            // effect journal: execute and verify replay hit
            const std::string key = "k:" + std::to_string(nextEffect++);
            EffectCallOptions options;
            options.cls = (rng() % 2U) == 0 ? ReplayClass::Pure : ReplayClass::AtMostOnce;
            int calls = 0;
            auto perform = [&calls](const std::string &, const Json &, const std::string &) {
                ++calls;
                return EffectExecution{true, objectOf({{"call", Json(calls)}}), ""};
            };
            EffectJournal journal(
                &state,
                [&executor](std::vector<Op> ops) { return executor.commitOps(std::move(ops)); },
                perform);
            auto first = journal.call(key, "pure.test", objectOf({{"i", Json(i)}}), options);
            check(first.has_value() && first->executed && calls == 1, "property.effect_first_exec");
            auto second = journal.call(key, "pure.test", objectOf({{"i", Json(i)}}), options);
            check(second.has_value() && second->hit && calls == 1 &&
                      canonical(first->value) == canonical(second->value),
                  "property.effect_replay_hit_consistent");
            effectResults[key] = calls;
            checkInvariants(state, "effect");
        }
    }
    check(aborts > 0, "property.covered_abort");
    check(!effectResults.empty(), "property.covered_effects");
    // Replay all journaled effect keys with fresh journal; no perform calls.
    int replayPerform = 0;
    EffectJournal replayJournal(
        &state, [&executor](std::vector<Op> ops) { return executor.commitOps(std::move(ops)); },
        [&replayPerform](const std::string &, const Json &, const std::string &) {
            ++replayPerform;
            return EffectExecution{true, Json(), ""};
        });
    for (const auto &[key, calls] : effectResults) {
        (void)calls;
        auto result = replayJournal.call(key, "pure.test", Json::object());
        check(result.has_value() && result->hit, "property.effect_all_replay_hit");
    }
    check(replayPerform == 0, "property.effect_no_execute_on_replay");
    checkInvariants(state, "final");
}

int main() {
    testRandomStateGraph();
    return g_fail == 0 ? 0 : 1;
}
