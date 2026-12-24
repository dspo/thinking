#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "kernel/state/state.h"
#include "kernel/task/scheduler.h"

using thinking::kernel::SessionState;
using thinking::kernel::TaskRecord;
using thinking::kernel::wakeState;

static int g_fail = 0;
static int g_checks = 0;

static void check(bool cond, const char *name) {
    ++g_checks;
    if (!cond) {
        std::printf("FAIL %s\n", name);
        ++g_fail;
    }
}

static TaskRecord record(const std::string &id, const std::string &status,
                         const std::optional<std::string> &owner = std::nullopt,
                         const std::optional<std::int64_t> &until = std::nullopt) {
    TaskRecord task;
    task.id = id;
    task.name = "task";
    task.version = "1.0.0";
    task.status = status;
    task.phase = "run";
    task.owner = owner;
    task.until = until;
    return task;
}

static void testAllStatusPairs() {
    const std::vector<std::string> statuses = {"pending",    "running", "waiting", "sleeping",
                                               "completing", "done",    "failed"};
    for (const auto &s1 : statuses) {
        for (const auto &s2 : statuses) {
            for (int sleeping = 0; sleeping < 2; ++sleeping) {
                for (int effects = 0; effects < 2; ++effects) {
                    SessionState state;
                    state.tasks.emplace(
                        "t-1-0",
                        record("t-1-0", s1, std::nullopt,
                               s1 == "sleeping" ? std::optional<std::int64_t>(150) : std::nullopt));
                    state.tasks.emplace(
                        "t-2-0",
                        record("t-2-0", s2, std::nullopt,
                               s2 == "sleeping" ? std::optional<std::int64_t>(50) : std::nullopt));
                    if (sleeping == 1) {
                        state.tasks.emplace("t-3-0",
                                            record("t-3-0", "sleeping", std::nullopt, 300));
                    }
                    auto wake = wakeState(state, effects);
                    bool expectedActive = effects > 0 || s1 == "pending" || s1 == "running" ||
                                          s2 == "pending" || s2 == "running";
                    std::optional<std::int64_t> expectedAt;
                    if (!expectedActive) {
                        for (const auto &[id, task] : state.tasks) {
                            (void)id;
                            if (task.status == "sleeping" && task.until) {
                                if (!expectedAt || *task.until < *expectedAt)
                                    expectedAt = task.until;
                            }
                        }
                    }
                    check(wake.active == expectedActive, "truth.active_pair");
                    check(wake.at == expectedAt, "truth.at_pair");
                }
            }
        }
    }
}

static void testCompletingRecursion() {
    // completing with no children, no active descendants -> idle.
    {
        SessionState state;
        state.tasks.emplace("t-1-0", record("t-1-0", "completing"));
        auto wake = wakeState(state);
        check(!wake.active && !wake.at, "truth.completing_alone_idle");
    }
    // completing -> waiting/sleeping children -> idle with min until.
    {
        SessionState state;
        state.tasks.emplace("t-1-0", record("t-1-0", "completing"));
        state.tasks.emplace("t-2-0", record("t-2-0", "waiting", "t-1-0"));
        state.tasks.emplace("t-3-0", record("t-3-0", "sleeping", "t-1-0", 400));
        state.tasks.emplace("t-4-0", record("t-4-0", "sleeping", "t-1-0", 250));
        auto wake = wakeState(state);
        check(!wake.active && wake.at && *wake.at == 250, "truth.completing_idle_descendants");
    }
    // completing -> pending/running child -> active.
    for (const std::string &childStatus :
         std::initializer_list<std::string>{"pending", "running"}) {
        SessionState state;
        state.tasks.emplace("t-1-0", record("t-1-0", "completing"));
        state.tasks.emplace("t-2-0", record("t-2-0", childStatus, "t-1-0"));
        auto wake = wakeState(state);
        check(wake.active && !wake.at, "truth.completing_active_child");
    }
    // nested completing -> completing -> pending -> active.
    {
        SessionState state;
        state.tasks.emplace("t-1-0", record("t-1-0", "completing"));
        state.tasks.emplace("t-2-0", record("t-2-0", "completing", "t-1-0"));
        state.tasks.emplace("t-3-0", record("t-3-0", "completing", "t-2-0"));
        state.tasks.emplace("t-4-0", record("t-4-0", "running", "t-3-0"));
        auto wake = wakeState(state);
        check(wake.active && !wake.at, "truth.completing_nested_active");
    }
    // done/failed children do not activate completing parent.
    {
        SessionState state;
        state.tasks.emplace("t-1-0", record("t-1-0", "completing"));
        state.tasks.emplace("t-2-0", record("t-2-0", "done", "t-1-0"));
        state.tasks.emplace("t-3-0", record("t-3-0", "failed", "t-1-0"));
        auto wake = wakeState(state);
        check(!wake.active && !wake.at, "truth.completing_terminal_children_idle");
    }
    // effect in flight always activates even if all tasks idle/sleeping.
    {
        SessionState state;
        state.tasks.emplace("t-1-0", record("t-1-0", "sleeping", std::nullopt, 100));
        auto wake = wakeState(state, 1);
        check(wake.active && !wake.at, "truth.effect_inflight_overrides_sleep");
    }
    // only terminal tasks -> inactive, no at.
    {
        SessionState state;
        state.tasks.emplace("t-1-0", record("t-1-0", "done"));
        state.tasks.emplace("t-2-0", record("t-2-0", "failed"));
        auto wake = wakeState(state);
        check(!wake.active && !wake.at, "truth.terminal_idle");
    }
}

int main() {
    testAllStatusPairs();
    testCompletingRecursion();
    std::printf("truth checks: %d failures: %d\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
