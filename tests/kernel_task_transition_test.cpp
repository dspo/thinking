#include <cstdio>
#include <string>
#include <vector>

#include "kernel/task/transition.h"

using thinking::kernel::applyTaskOp;
using thinking::kernel::isRecoveredRunning;
using thinking::kernel::isValidWaitingOnToken;
using thinking::kernel::Json;
using thinking::kernel::SessionState;
using thinking::kernel::TaskOp;
using thinking::kernel::TaskRecord;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static SessionState stateWith(const std::string &status, const std::string &owner = "") {
    SessionState state;
    TaskRecord task;
    task.id = "t-1-0";
    task.name = "generation";
    task.version = "1.0.0";
    task.status = status;
    task.phase = "run";
    task.attempt = status == "running" ? 1 : 0;
    task.createdAt = 1;
    task.updatedAt = 1;
    if (!owner.empty()) task.owner = owner;
    if (status == "waiting") task.waitingOn = {"signal:x"};
    if (status == "sleeping") task.until = 100;
    state.tasks.emplace(task.id, task);
    state.seq = 1;
    return state;
}

static TaskOp opFor(const std::string &type) {
    TaskOp op;
    op.type = type;
    op.id = "t-1-0";
    if (type == "wait") op.waitingOn = {"signal:done"};
    if (type == "sleep") op.until = 200;
    if (type == "fail") {
        op.error = "boom";
        op.errorKind = "failed";
    }
    if (type == "upgrade") op.version = "1.1.0";
    if (type == "requeue") op.phase = "run";
    return op;
}

static void testTransitionTable() {
    const std::vector<std::string> statuses = {"pending",    "running", "waiting", "sleeping",
                                               "completing", "done",    "failed"};
    for (const auto &status : statuses) {
        for (const std::string &type : std::initializer_list<std::string>{
                 "start", "wait", "sleep", "requeue", "completing", "done", "fail", "upgrade"}) {
            bool expected = false;
            if (type == "start") expected = status == "pending";
            if (type == "wait" || type == "sleep") expected = status == "running";
            if (type == "requeue") {
                expected = status == "running" || status == "waiting" || status == "sleeping";
            }
            if (type == "completing") expected = status == "running";
            if (type == "done") expected = status == "running" || status == "completing";
            if (type == "fail") {
                expected = status == "pending" || status == "running" || status == "waiting" ||
                           status == "sleeping" || status == "completing";
            }
            if (type == "upgrade") {
                expected = status == "pending" || status == "waiting" || status == "sleeping";
            }
            SessionState state = stateWith(status);
            auto result = applyTaskOp(&state, opFor(type), 2);
            if (result.has_value() != expected) {
                std::printf("FAIL transition %s from %s expected=%d got=%d\n", type.c_str(),
                            status.c_str(), expected, result.has_value());
                ++g_fail;
            } else {
                std::printf("PASS transition %s from %s\n", type.c_str(), status.c_str());
            }
            if (!result && result.error().code != "invalid_task_op") ++g_fail;
            if (expected) {
                const auto &task = state.tasks.at("t-1-0");
                if (type == "start") {
                    check(task.status == "running" && task.attempt == 1,
                          "transition.start_attempt");
                } else if (type == "wait") {
                    check(task.status == "waiting" && task.waitingOn.size() == 1,
                          "transition.wait_state");
                } else if (type == "sleep") {
                    check(task.status == "sleeping" && task.until == 200, "transition.sleep_state");
                } else if (type == "requeue") {
                    check(task.status == "pending" && task.waitingOn.empty() && !task.until,
                          "transition.requeue_clears_waits");
                } else if (type == "completing") {
                    check(task.status == "completing", "transition.completing_state");
                } else if (type == "done") {
                    check(task.status == "done", "transition.done_state");
                } else if (type == "fail") {
                    check(task.status == "failed" && task.error == "boom" &&
                              task.errorKind == "failed",
                          "transition.fail_state");
                } else if (type == "upgrade") {
                    check(task.version == "1.1.0" && task.status == status,
                          "transition.upgrade_keeps_status");
                }
            }
        }
    }
}

static void testTransitionDetails() {
    check(isValidWaitingOnToken("signal:abc"), "transition.token.signal");
    check(isValidWaitingOnToken("task:t-1-0"), "transition.token.task");
    check(isValidWaitingOnToken("session:0190f0e0"), "transition.token.session");
    check(!isValidWaitingOnToken("signal:"), "transition.token.empty_signal");
    check(!isValidWaitingOnToken("task:"), "transition.token.empty_task");
    check(!isValidWaitingOnToken("session:"), "transition.token.empty_session");
    check(!isValidWaitingOnToken("other:x"), "transition.token.other");
    check(!isValidWaitingOnToken(""), "transition.token.empty");

    {
        SessionState state = stateWith("running");
        TaskOp wait = opFor("wait");
        wait.waitingOn = {"nope:x"};
        check(!applyTaskOp(&state, wait, 2).has_value(), "transition.wait.bad_token");
        wait.waitingOn = {"signal:ok"};
        wait.checkpoint = thinking::kernel::objectOf({{"n", Json(1)}});
        auto res = applyTaskOp(&state, wait, 2);
        check(res.has_value() && state.tasks.at("t-1-0").checkpoint.has_value(),
              "transition.wait.sets_checkpoint");
    }
    {
        SessionState state = stateWith("running");
        TaskOp sleep = opFor("sleep");
        check(applyTaskOp(&state, sleep, 2).has_value() && state.tasks.at("t-1-0").until == 200,
              "transition.sleep.until");
        TaskOp requeue = opFor("requeue");
        check(applyTaskOp(&state, requeue, 3).has_value() &&
                  state.tasks.at("t-1-0").status == "pending" &&
                  !state.tasks.at("t-1-0").until.has_value(),
              "transition.requeue.from_sleeping");
    }
    {
        SessionState state = stateWith("pending");
        TaskOp upgrade = opFor("upgrade");
        upgrade.checkpoint = thinking::kernel::objectOf({{"migrated", Json(true)}});
        check(applyTaskOp(&state, upgrade, 2).has_value() &&
                  state.tasks.at("t-1-0").checkpoint.has_value(),
              "transition.upgrade.checkpoint");
        upgrade.version = "bad";
        check(!applyTaskOp(&state, upgrade, 3).has_value(), "transition.upgrade.bad_semver");
    }
    {
        SessionState state = stateWith("pending");
        check(applyTaskOp(&state, opFor("start"), 2).has_value(), "transition.done_setup_start");
        TaskOp wait = opFor("wait");
        check(applyTaskOp(&state, wait, 3).has_value(), "transition.done_setup_wait");
        TaskOp fail = opFor("fail");
        fail.errorKind.reset();
        check(applyTaskOp(&state, fail, 4).has_value() && state.tasks.at("t-1-0").errorKind.empty(),
              "transition.fail.optional_error_kind");
    }
    {
        SessionState state = stateWith("completing");
        TaskRecord child;
        child.id = "t-2-0";
        child.name = "tool";
        child.version = "1.0.0";
        child.status = "running";
        child.phase = "run";
        child.owner = "t-1-0";
        state.tasks.emplace(child.id, child);
        TaskOp done = opFor("done");
        done.result = thinking::kernel::objectOf({{"ok", Json(true)}});
        check(!applyTaskOp(&state, done, 2).has_value(), "transition.done.blocks_live_child");
        state.tasks.at("t-2-0").status = "failed";
        check(applyTaskOp(&state, done, 3).has_value(), "transition.done.after_child_terminal");
        check(state.tasks.at("t-1-0").result.has_value(), "transition.done.keeps_result");
    }
    {
        TaskRecord running;
        running.status = "running";
        check(!isRecoveredRunning(running, true), "transition.recovery.inflight_running");
        check(isRecoveredRunning(running, false), "transition.recovery.unowned_running");
        running.status = "pending";
        check(!isRecoveredRunning(running, false), "transition.recovery.pending_not_running");
    }
}

int main() {
    testTransitionTable();
    testTransitionDetails();
    return g_fail == 0 ? 0 : 1;
}
