#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/signal/signals.h"
#include "kernel/state/apply.h"
#include "kernel/task/abort.h"
#include "kernel/task/ownership.h"
#include "kernel/task/scheduler.h"

using thinking::kernel::AbortCoordinator;
using thinking::kernel::AbortProgress;
using thinking::kernel::allOwnedTerminal;
using thinking::kernel::applyCommit;
using thinking::kernel::childTaskIds;
using thinking::kernel::Error;
using thinking::kernel::isTerminalStatus;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::ownedSessionIds;
using thinking::kernel::ownershipPostOrder;
using thinking::kernel::Scheduler;
using thinking::kernel::SchedulerOptions;
using thinking::kernel::SessionState;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;
using thinking::kernel::TaskRecord;
using thinking::kernel::waitingSatisfied;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

struct Env {
    SessionState state;
    std::vector<std::vector<Op>> history;

    std::expected<void, Error> commit(std::vector<Op> ops) {
        history.push_back(ops);
        auto applied = applyCommit(&state, state.seq + 1, ops);
        if (!applied) return std::unexpected(applied.error());
        return {};
    }

    std::string createTask(const std::optional<std::string> &owner = std::nullopt,
                           const std::optional<Json> &checkpoint = std::nullopt) {
        const std::uint64_t seq = state.seq + 1;
        TaskOp create;
        create.type = "create";
        create.id = taskId(seq, 0);
        create.name = "generation";
        create.version = "1.0.0";
        create.phase = "run";
        create.owner = owner;
        create.checkpoint = checkpoint;
        const std::string id = create.id;
        check(commit({Op{create}}).has_value(), "ownership.setup.create");
        return id;
    }

    void transition(const std::string &id, const std::string &type) {
        TaskOp op;
        op.type = type;
        op.id = id;
        if (type == "wait") op.waitingOn = {"signal:go"};
        if (type == "fail") op.error = "aborted";
        check(commit({Op{op}}).has_value(), "ownership.setup.transition");
    }

    void running(const std::string &id) { transition(id, "start"); }
};

static void testTreeAndTerminalChecks() {
    Env env;
    const std::string parent = env.createTask();
    const std::string childA = env.createTask(parent);
    const std::string childB = env.createTask(parent);
    const std::string grand = env.createTask(childA);
    auto order = ownershipPostOrder(env.state, parent);
    check(order == std::vector<std::string>({grand, childA, childB, parent}),
          "ownership.postorder_children_before_parent");
    check(childTaskIds(env.state, parent) == std::vector<std::string>({childA, childB}),
          "ownership.child_ids_sorted");
    check(ownershipPostOrder(env.state, "missing").empty(), "ownership.missing_empty");
    check(!allOwnedTerminal(env.state, parent), "ownership.not_terminal_initially");

    Env sessions;
    const std::string withSession =
        sessions.createTask(std::nullopt, objectOf({{"childSessionId", Json("child-session-1")}}));
    const std::string withSessions = sessions.createTask(
        std::nullopt,
        objectOf({{"childSessionIds", thinking::kernel::arrayOf({Json("s1"), Json("s2")})}}));
    check(ownedSessionIds(sessions.state, withSession) ==
              std::vector<std::string>({"child-session-1"}),
          "ownership.session_id_from_checkpoint");
    check(ownedSessionIds(sessions.state, withSessions) == std::vector<std::string>({"s1", "s2"}),
          "ownership.session_ids_from_checkpoint");
    bool terminalFlag = false;
    auto callback = [&terminalFlag](std::string_view) { return terminalFlag; };
    check(!allOwnedTerminal(sessions.state, withSession, callback),
          "ownership.session_blocks_terminal");
    terminalFlag = true;
    check(allOwnedTerminal(sessions.state, withSession, callback),
          "ownership.session_terminal_allows");
    check(isTerminalStatus("done") && isTerminalStatus("failed") && !isTerminalStatus("completing"),
          "ownership.is_terminal_status");

    // Cross-session waitingOn helper callback.
    terminalFlag = false;
    check(!waitingSatisfied(sessions.state, {"session:child"},
                            [&terminalFlag](std::string_view) { return terminalFlag; }),
          "ownership.wait_session_false");
    terminalFlag = true;
    check(waitingSatisfied(sessions.state, {"session:child"},
                           [&terminalFlag](std::string_view) { return terminalFlag; }),
          "ownership.wait_session_true");
}

static void testImmediateAbortBottomUp() {
    Env env;
    const std::string parent = env.createTask();
    const std::string child = env.createTask(parent);
    const std::string grand = env.createTask(child);
    const std::string pendingChild = env.createTask(parent);
    env.running(parent);
    env.running(child);
    env.running(grand);

    std::vector<std::string> cancelOrder;
    AbortCoordinator coordinator(
        &env.state, [&env](std::vector<Op> ops) { return env.commit(std::move(ops)); },
        [&cancelOrder](std::string_view id, int attempt, std::function<void()> onSettled) {
            cancelOrder.emplace_back(id);
            (void)attempt;
            onSettled();
        });
    auto result = coordinator.requestAbort(parent);
    check(result.has_value(), "abort.immediate.ok");
    if (result) {
        check(result->done, "abort.immediate.done");
        check(result->waitingFor.empty(), "abort.immediate.no_waiting");
        check(result->abortedIds == std::vector<std::string>({pendingChild, grand, child, parent}),
              "abort.immediate.postorder_aborted_ids");
    }
    check(cancelOrder == std::vector<std::string>({grand, child, parent}),
          "abort.immediate.cancels_bottom_up");
    for (const auto &id : {parent, child, grand, pendingChild}) {
        const auto &task = env.state.tasks.at(id);
        check(task.status == "failed" && task.error == "aborted" && task.errorKind == "aborted",
              "abort.immediate.all_failed_aborted");
    }
    check(!coordinator.isAbortPending(parent), "abort.immediate.not_pending_anymore");
}

static void testDelayedAbortAndRace() {
    Env env;
    const std::string parent = env.createTask();
    const std::string child = env.createTask(parent);
    env.running(parent);
    env.running(child);
    std::map<std::string, std::function<void()>> callbacks;
    std::vector<std::string> cancelOrder;
    AbortCoordinator coordinator(
        &env.state, [&env](std::vector<Op> ops) { return env.commit(std::move(ops)); },
        [&callbacks, &cancelOrder](std::string_view id, int attempt,
                                   std::function<void()> onSettled) {
            (void)attempt;
            cancelOrder.emplace_back(id);
            callbacks[std::string(id)] = std::move(onSettled);
        });
    auto first = coordinator.requestAbort(parent);
    check(first.has_value() && !first->done, "abort.delayed.waiting");
    if (first) {
        check(first->waitingFor == std::vector<std::string>({child}),
              "abort.delayed.waits_child_only");
    }
    check(cancelOrder == std::vector<std::string>({child}),
          "abort.delayed.parent_cancel_waits_child");
    check(env.state.tasks.at(child).status == "running" &&
              env.state.tasks.at(parent).status == "running",
          "abort.delayed.states_preserved");
    check(coordinator.isAbortPending(child) && coordinator.isAbortPending(parent),
          "abort.delayed.pending_marked");
    // Host drops a late Done outcome for an abort-pending task (isAbortPending check);
    // here we assert the guard is true before settle and then settle aborts the task.
    check(callbacks.contains(child), "abort.delayed.child_callback_registered");
    callbacks[child]();
    check(env.state.tasks.at(child).status == "failed" &&
              env.state.tasks.at(child).errorKind == "aborted",
          "abort.delayed.child_settled_aborted");
    check(cancelOrder == std::vector<std::string>({child, parent}),
          "abort.delayed.parent_cancelled_after_child");
    check(callbacks.contains(parent), "abort.delayed.parent_callback_registered");
    auto mid = coordinator.advance();
    check(mid.has_value() && !mid->done && mid->waitingFor == std::vector<std::string>({parent}) &&
              env.state.tasks.at(parent).status == "running",
          "abort.delayed.parent_waiting_settle");
    callbacks[parent]();
    check(env.state.tasks.at(parent).status == "failed" &&
              env.state.tasks.at(parent).error == "aborted",
          "abort.delayed.parent_aborted_last");
    auto done = coordinator.advance();
    check(done.has_value() && done->done, "abort.delayed.done");
    check(env.state.tasks.at(parent).status != "done", "abort.delayed.late_done_discarded");
}

static void testCompletingAndOwnedSessions() {
    Env env;
    const std::string parent = env.createTask();
    const std::string child = env.createTask(parent);
    env.running(parent);
    env.transition(child, "start");
    env.transition(parent, "completing");
    AbortCoordinator coordinator(
        &env.state, [&env](std::vector<Op> ops) { return env.commit(std::move(ops)); });
    auto result = coordinator.requestAbort(parent);
    check(result.has_value() && result->done, "abort.completing.ok");
    if (result) {
        check(result->abortedIds == std::vector<std::string>({child, parent}),
              "abort.completing.child_then_parent");
    }
    check(env.state.tasks.at(child).status == "failed" &&
              env.state.tasks.at(parent).status == "failed",
          "abort.completing.both_failed");

    Env sessionEnv;
    const std::string ownerTask =
        sessionEnv.createTask(std::nullopt, objectOf({{"childSessionId", Json("child-sess")}}));
    sessionEnv.running(ownerTask);
    sessionEnv.transition(ownerTask, "completing");
    bool sessionTerminal = false;
    AbortCoordinator sessionCoordinator(
        &sessionEnv.state,
        [&sessionEnv](std::vector<Op> ops) { return sessionEnv.commit(std::move(ops)); }, {},
        [&sessionTerminal](std::string_view id) {
            (void)id;
            return sessionTerminal;
        });
    auto blocked = sessionCoordinator.requestAbort(ownerTask);
    check(blocked.has_value() && !blocked->done &&
              sessionEnv.state.tasks.at(ownerTask).status == "completing",
          "abort.completing.session_blocks");
    if (blocked) {
        check(blocked->waitingFor == std::vector<std::string>({"session:child-sess"}),
              "abort.completing.session_wait_reported");
    }
    sessionTerminal = true;
    auto resumed = sessionCoordinator.advance();
    check(resumed.has_value() && resumed->done &&
              sessionEnv.state.tasks.at(ownerTask).status == "failed",
          "abort.completing.session_terminal_finishes");
}

int main() {
    testTreeAndTerminalChecks();
    testImmediateAbortBottomUp();
    testDelayedAbortAndRace();
    testCompletingAndOwnedSessions();
    return g_fail == 0 ? 0 : 1;
}
