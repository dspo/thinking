#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/state/apply.h"
#include "kernel/task/scheduler.h"
#include "kernel/task/transition.h"

using thinking::kernel::applyCommit;
using thinking::kernel::Error;
using thinking::kernel::isRecoveredRunning;
using thinking::kernel::Json;
using thinking::kernel::Op;
using thinking::kernel::Scheduler;
using thinking::kernel::SchedulerOptions;
using thinking::kernel::SessionState;
using thinking::kernel::SessionTerminalFn;
using thinking::kernel::SignalOp;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;
using thinking::kernel::TaskRecord;
using thinking::kernel::wakeState;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

struct Env {
    SessionState state;

    std::expected<void, Error> commit(std::vector<Op> ops) {
        auto applied = applyCommit(&state, state.seq + 1, ops);
        if (!applied) return std::unexpected(applied.error());
        return {};
    }

    Scheduler scheduler(SchedulerOptions options = {}, SessionTerminalFn terminal = {}) {
        return Scheduler(
            &state, [this](std::vector<Op> ops) { return this->commit(std::move(ops)); }, options,
            std::move(terminal));
    }

    std::string createTask(const std::string &name = "generation",
                           const std::vector<std::string> &locks = {},
                           const std::optional<std::string> &owner = std::nullopt) {
        const std::uint64_t seq = state.seq + 1;
        TaskOp create;
        create.type = "create";
        create.id = taskId(seq, 0);
        create.name = name;
        create.version = "1.0.0";
        create.phase = "run";
        create.locks = locks;
        create.owner = owner;
        const std::string id = create.id;
        auto result = commit({Op{create}});
        check(result.has_value(), "scheduler.setup.create");
        return id;
    }

    void setStatus(const std::string &id, const std::string &type,
                   std::optional<std::vector<std::string>> waitingOn = std::nullopt,
                   std::optional<std::int64_t> until = std::nullopt) {
        TaskOp op;
        op.type = type;
        op.id = id;
        if (waitingOn) op.waitingOn = *waitingOn;
        if (until) op.until = until;
        if (type == "fail") op.error = "aborted";
        auto result = commit({Op{op}});
        check(result.has_value(), "scheduler.setup.transition");
    }
};

static void testDeterministicOrderAndLimit() {
    Env env;
    const std::string a = env.createTask();
    const std::string b = env.createTask();
    const std::string c = env.createTask();
    SchedulerOptions opts;
    opts.maxParallel = 2;
    opts.sessionId = "session-1";
    auto scheduler = env.scheduler(opts);
    auto first = scheduler.pump(100);
    check(first.has_value() && first->size() == 2, "scheduler.max_parallel_two");
    if (first) {
        check((*first)[0].taskId == a && (*first)[1].taskId == b, "scheduler.creation_order");
        check((*first)[0].attempt == 1 && (*first)[0].sessionId == "session-1" &&
                  (*first)[0].phase == "run",
              "scheduler.step_request_fields");
    }
    check(env.state.tasks.at(a).status == "running" && env.state.tasks.at(b).status == "running" &&
              env.state.tasks.at(c).status == "pending",
          "scheduler.running_limit_state");
    const std::uint64_t seqAfterStart = env.state.seq;
    auto second = scheduler.pump(100);
    check(second.has_value() && second->empty() && env.state.seq == seqAfterStart,
          "scheduler.no_extra_start_when_full");
    check(scheduler.inFlightCount() == 2, "scheduler.inflight_two");

    env.setStatus(a, "done");
    scheduler.markCompleted(a, 1);
    auto third = scheduler.pump(100);
    check(third.has_value() && third->size() == 1 && (*third)[0].taskId == c &&
              env.state.tasks.at(c).attempt == 1,
          "scheduler.next_task_after_completion");
    check(scheduler.inFlightCount() == 2, "scheduler.inflight_replenished");
}

static void testLocks() {
    Env env;
    const std::string a = env.createTask("generation", {"path:/a"});
    const std::string b = env.createTask("generation", {"path:/a"});
    const std::string c = env.createTask("generation", {});
    auto scheduler = env.scheduler(SchedulerOptions{8, "s"});
    auto first = scheduler.pump(0);
    check(first.has_value() && first->size() == 2, "scheduler.locks.two_started");
    if (first) {
        check((*first)[0].taskId == a && (*first)[1].taskId == c,
              "scheduler.locks.skips_conflict_and_keeps_later");
    }
    check(env.state.tasks.at(b).status == "pending", "scheduler.locks.conflict_stays_pending");
    env.setStatus(a, "done");
    scheduler.markCompleted(a, 1);
    auto second = scheduler.pump(0);
    check(second.has_value() && second->size() == 1 && (*second)[0].taskId == b,
          "scheduler.locks.starts_after_release");
}

static void testWaitSleepAndSessionWait() {
    Env env;
    const std::string a = env.createTask();
    auto scheduler = env.scheduler(SchedulerOptions{8, "s"});
    auto first = scheduler.pump(0);
    check(first.has_value() && first->size() == 1 && (*first)[0].taskId == a,
          "scheduler.wait.setup_start");

    env.setStatus(a, "wait", std::vector<std::string>{"signal:go"});
    scheduler.markCompleted(a, 1);
    auto blocked = scheduler.pump(1000);
    check(blocked.has_value() && blocked->empty(), "scheduler.wait.blocked_without_signal");
    SignalOp signal;
    signal.key = "go";
    signal.name = "go-signal";
    signal.version = 1;
    signal.value = Json(1);
    check(env.commit({Op{signal}}).has_value(), "scheduler.wait.write_signal");
    auto woken = scheduler.pump(1000);
    check(woken.has_value() && woken->size() == 1 && (*woken)[0].taskId == a &&
              (*woken)[0].attempt == 2 && env.state.tasks.at(a).status == "running" &&
              env.state.tasks.at(a).attempt == 2,
          "scheduler.wait.wakes_and_restarts");
    check(env.state.tasks.at(a).phase == "run", "scheduler.wait.preserves_phase");

    // Signal already present before waiting: immediate wake on next pump.
    env.setStatus(a, "wait", std::vector<std::string>{"signal:go"});
    scheduler.markCompleted(a, 2);
    auto already = scheduler.pump(1000);
    check(already.has_value() && already->size() == 1 && (*already)[0].attempt == 3,
          "scheduler.wait.preexisting_signal_immediate");

    // Sleep until clock reaches deadline.
    env.setStatus(a, "sleep", std::nullopt, 5000);
    scheduler.markCompleted(a, 3);
    auto before = scheduler.pump(4999);
    check(before.has_value() && before->empty(), "scheduler.sleep.before_deadline");
    auto atDeadline = scheduler.pump(5000);
    check(atDeadline.has_value() && atDeadline->size() == 1 && (*atDeadline)[0].attempt == 4,
          "scheduler.sleep.wakes_at_until");

    // Session wait callback.
    Env sessionEnv;
    const std::string childTask = sessionEnv.createTask();
    auto setupScheduler = sessionEnv.scheduler(SchedulerOptions{8, "s"});
    auto started = setupScheduler.pump(0);
    check(started.has_value() && (*started)[0].taskId == childTask, "scheduler.session.setup");
    sessionEnv.setStatus(childTask, "wait", std::vector<std::string>{"session:child-session"});
    setupScheduler.markCompleted(childTask, 1);
    bool terminal = false;
    auto terminalScheduler = sessionEnv.scheduler(
        SchedulerOptions{8, "s"},
        [&terminal](std::string_view id) { return terminal && id == "child-session"; });
    auto blockedSession = terminalScheduler.pump(0);
    check(blockedSession.has_value() && blockedSession->empty(),
          "scheduler.session.blocked_until_terminal_callback");
    terminal = true;
    auto resumed = terminalScheduler.pump(0);
    check(resumed.has_value() && resumed->size() == 1 && (*resumed)[0].taskId == childTask &&
              (*resumed)[0].attempt == 2,
          "scheduler.session.wakes_when_terminal_true");
}

static void testRecoveryAndOwnershipFiltering() {
    Env env;
    const std::string a = env.createTask();
    TaskOp start;
    start.type = "start";
    start.id = a;
    check(env.commit({Op{start}}).has_value(), "scheduler.recovery.start_direct");
    check(env.state.tasks.at(a).attempt == 1 && isRecoveredRunning(env.state.tasks.at(a), false),
          "scheduler.recovery.running_persisted");
    auto scheduler = env.scheduler(SchedulerOptions{8, "s"});
    auto resumed = scheduler.pump(0);
    check(resumed.has_value() && resumed->size() == 1 && (*resumed)[0].taskId == a &&
              (*resumed)[0].attempt == 2 && env.state.tasks.at(a).status == "running",
          "scheduler.recovery.requeues_and_restarts");

    Env owned;
    const std::string parent = owned.createTask();
    owned.setStatus(parent, "fail");
    TaskOp childCreate;
    childCreate.type = "create";
    const std::uint64_t seq = owned.state.seq + 1;
    childCreate.id = taskId(seq, 0);
    childCreate.name = "generation";
    childCreate.version = "1.0.0";
    childCreate.phase = "run";
    childCreate.owner = parent;
    const std::string blockedChild = childCreate.id;
    check(owned.commit({Op{childCreate}}).has_value(), "scheduler.owner.child_create");
    TaskOp orphanCreate;
    orphanCreate.type = "create";
    const std::uint64_t seq2 = owned.state.seq + 1;
    orphanCreate.id = taskId(seq2, 0);
    orphanCreate.name = "generation";
    orphanCreate.version = "1.0.0";
    orphanCreate.phase = "run";
    orphanCreate.owner = "t-999-0";
    const std::string orphan = orphanCreate.id;
    check(owned.commit({Op{orphanCreate}}).has_value(), "scheduler.owner.orphan_create");
    auto ownedScheduler = owned.scheduler(SchedulerOptions{8, "s"});
    auto result = ownedScheduler.pump(0);
    check(result.has_value() && result->size() == 1 && (*result)[0].taskId == orphan,
          "scheduler.owner.failed_owner_blocks_orphan_allowed");
    check(owned.state.tasks.at(blockedChild).status == "pending",
          "scheduler.owner.child_not_scheduled");
}

static TaskRecord makeRecord(const std::string &id, const std::string &status,
                             const std::optional<std::string> &owner = std::nullopt,
                             const std::optional<std::int64_t> &until = std::nullopt) {
    TaskRecord rec;
    rec.id = id;
    rec.name = "task";
    rec.version = "1.0.0";
    rec.status = status;
    rec.phase = "run";
    rec.owner = owner;
    rec.until = until;
    return rec;
}

static void testWakeStateTruthTable() {
    {
        SessionState empty;
        auto wake = wakeState(empty);
        check(!wake.active && !wake.at, "scheduler.wake.empty");
    }
    {
        SessionState state;
        state.tasks.emplace("t-1-0", makeRecord("t-1-0", "sleeping", std::nullopt, 100));
        state.tasks.emplace("t-2-0", makeRecord("t-2-0", "sleeping", std::nullopt, 50));
        auto wake = wakeState(state);
        check(!wake.active && wake.at && *wake.at == 50, "scheduler.wake.sleeping_min");
        auto active = wakeState(state, 1);
        check(active.active && !active.at, "scheduler.wake.inflight_effect_active");
    }
    {
        SessionState state;
        state.tasks.emplace("t-1-0", makeRecord("t-1-0", "waiting"));
        state.tasks.emplace("t-2-0", makeRecord("t-2-0", "sleeping", std::nullopt, 300));
        auto wake = wakeState(state);
        check(!wake.active && wake.at && *wake.at == 300, "scheduler.wake.waiting_sleeping");
    }
    for (const std::string &status : std::initializer_list<std::string>{"pending", "running"}) {
        SessionState state;
        state.tasks.emplace("t-1-0", makeRecord("t-1-0", status));
        state.tasks.emplace("t-2-0", makeRecord("t-2-0", "sleeping", std::nullopt, 300));
        auto wake = wakeState(state);
        check(wake.active && !wake.at, "scheduler.wake.pending_running_active");
    }
    {
        SessionState state;
        state.tasks.emplace("t-1-0", makeRecord("t-1-0", "completing"));
        state.tasks.emplace("t-2-0", makeRecord("t-2-0", "waiting", "t-1-0"));
        state.tasks.emplace("t-3-0", makeRecord("t-3-0", "sleeping", "t-1-0", 700));
        auto wake = wakeState(state);
        check(!wake.active && wake.at && *wake.at == 700, "scheduler.wake.completing_idle_owned");
    }
    {
        SessionState state;
        state.tasks.emplace("t-1-0", makeRecord("t-1-0", "completing"));
        state.tasks.emplace("t-2-0", makeRecord("t-2-0", "pending", "t-1-0"));
        auto wake = wakeState(state);
        check(wake.active && !wake.at, "scheduler.wake.completing_active_descendant");
    }
    {
        SessionState state;
        state.tasks.emplace("t-1-0", makeRecord("t-1-0", "done"));
        state.tasks.emplace("t-2-0", makeRecord("t-2-0", "failed"));
        auto wake = wakeState(state);
        check(!wake.active && !wake.at, "scheduler.wake.terminal_idle");
    }
    {
        SessionState state;
        state.tasks.emplace("t-1-0", makeRecord("t-1-0", "completing"));
        state.tasks.emplace("t-2-0", makeRecord("t-2-0", "completing", "t-1-0"));
        state.tasks.emplace("t-3-0", makeRecord("t-3-0", "pending", "t-2-0"));
        auto wake = wakeState(state);
        check(wake.active, "scheduler.wake.nested_completing_active");
    }
}

int main() {
    testDeterministicOrderAndLimit();
    testLocks();
    testWaitSleepAndSessionWait();
    testRecoveryAndOwnershipFiltering();
    testWakeStateTruthTable();
    return g_fail == 0 ? 0 : 1;
}
