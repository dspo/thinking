#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/log/reader.h"
#include "kernel/task/scheduler.h"
#include "kernel/task/step.h"
#include "support/fake_executor.h"

using thinking::kernel::applyOutcome;
using thinking::kernel::createSessionDir;
using thinking::kernel::EntryOp;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::LogHeader;
using thinking::kernel::LogReader;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::Outcome;
using thinking::kernel::OutcomeKind;
using thinking::kernel::Scheduler;
using thinking::kernel::SchedulerOptions;
using thinking::kernel::Session;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;
using thinking::test::FakeTaskCatalog;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::vector<Op> yieldOps(const Session &session, const FakeTaskCatalog &catalog,
                                const std::string &point) {
    const auto task = session.state().tasks.find("t-1-0");
    if (task == session.state().tasks.end()) return {};
    Outcome outcome;
    outcome.kind = OutcomeKind::Yield;
    outcome.nextPhase = "run";
    outcome.checkpoint = objectOf({{"after", Json(point)}});
    EntryOp draft;
    draft.kind = "user";
    draft.body = objectOf(
        {{"message", objectOf({{"role", Json("user")}, {"content", Json("draft-" + point)}})}});
    outcome.draftOps.emplace_back(draft);
    auto ops = applyOutcome(session.state(), catalog, "t-1-0", task->second.attempt, outcome);
    if (!ops) return {};
    return *ops;
}

static void childScript(const std::string &dir, const std::string &point) {
    setenv("THINKING_CHAOS_KILL_AT", point.c_str(), 1);
    FakeTaskCatalog catalog;
    auto session = Session::openWritable(dir);
    if (!session) ::_exit(2);
    auto ops = yieldOps(*session, catalog, point);
    if (ops.empty()) ::_exit(3);
    auto result = session->commit(ops);
    if (!result) ::_exit(4);
    ::_exit(0);
}

static void setupSession(const std::string &dir) {
    check(createSessionDir(dir, LogHeader{1, "0190f0e0-0000-7000-8000-000000000031", 1700000000000})
              .has_value(),
          "chaos2.setup.header");
    auto session = Session::openWritable(dir);
    check(session.has_value(), "chaos2.setup.open");
    if (!session) return;
    TaskOp create;
    create.type = "create";
    create.id = taskId(1, 0);
    create.name = "generation";
    create.version = "1.0.0";
    create.phase = "run";
    check(session->commit({Op{create}}).has_value(), "chaos2.setup.create");
    TaskOp start;
    start.type = "start";
    start.id = create.id;
    check(session->commit({Op{start}}).has_value(), "chaos2.setup.start");
}

static void finishSession(const std::string &dir) {
    FakeTaskCatalog catalog;
    auto session = Session::openWritable(dir);
    check(session.has_value(), "chaos2.finish.open");
    if (!session) return;
    auto commitFn = [&session](std::vector<Op> ops) -> std::expected<void, Error> {
        auto result = session->commit(std::move(ops));
        if (!result) return std::unexpected(result.error());
        return {};
    };
    Scheduler scheduler(&session->mutableState(), commitFn, SchedulerOptions{4, "chaos-session"});
    auto pumped = scheduler.pump(0);
    check(pumped.has_value(), "chaos2.finish.pump");
    if (!pumped) return;
    for (const auto &request : *pumped) {
        Outcome done;
        done.kind = OutcomeKind::Done;
        done.result = objectOf({{"done", Json(true)}});
        auto ops = applyOutcome(session->state(), catalog, request.taskId, request.attempt, done);
        check(ops.has_value(), "chaos2.finish.apply_outcome");
        if (ops) {
            check(session->commit(*ops).has_value(), "chaos2.finish.commit");
            scheduler.markCompleted(request.taskId, request.attempt);
        }
    }
    auto reread = Session::openReadOnly(dir);
    check(reread.has_value() && reread->state().tasks.at("t-1-0").status == "done",
          "chaos2.finish.task_done");
}

static void testStepOutcomeBoundaries() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-chaos-step";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::vector<std::string> points = {
        "before_commit", "before_write", "write_half", "after_write_before_fsync",
        "after_fsync",   "after_commit",
    };
    for (const auto &point : points) {
        const auto dir = base / point;
        std::filesystem::create_directories(dir);
        setupSession(dir.string());
        const pid_t pid = ::fork();
        check(pid >= 0, "chaos2.fork");
        if (pid == 0) {
            childScript(dir.string(), point);
        }
        int status = 0;
        const pid_t waited = ::waitpid(pid, &status, 0);
        check(waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 137,
              "chaos2.child_killed_137");

        auto ro = Session::openReadOnly(dir.string());
        check(ro.has_value(), "chaos2.reopen_readonly_valid");
        if (!ro) continue;
        const auto &state = ro->state();
        check(state.seq == 2 || state.seq == 3, "chaos2.reopen_prefix_or_next");
        check(state.entries.contains("e-3-0") == (state.seq == 3),
              "chaos2.entry_and_commit_atomic_1");
        check((state.tasks.at("t-1-0").status == "pending") == (state.seq == 3),
              "chaos2.task_requeue_and_commit_atomic_2");
        check(state.tasks.at("t-1-0").checkpoint.has_value() == (state.seq == 3),
              "chaos2.checkpoint_and_commit_atomic_3");
        if (state.seq == 3) {
            const Json checkpoint = state.tasks.at("t-1-0").checkpoint.value_or(Json());
            check(state.entries.at("e-3-0").kind == "user" && checkpoint.find("after") &&
                      checkpoint.find("after")->asString() == point,
                  "chaos2.committed_batch_content_matches");
        }
        finishSession(dir.string());
        auto finalRead = Session::openReadOnly(dir.string());
        check(finalRead.has_value(), "chaos2.final_read");
        if (finalRead) {
            check(finalRead->state().entries.contains("e-3-0") == (state.seq == 3),
                  "chaos2.final_entry_preserved_if_committed");
            auto reader = LogReader::openReadOnly(dir.string());
            check(reader.has_value() && reader->commits().size() == finalRead->state().seq &&
                      reader->tailSeq() == finalRead->state().seq,
                  "chaos2.final_log_contiguous");
        }
    }
}

int main() {
    testStepOutcomeBoundaries();
    return g_fail == 0 ? 0 : 1;
}
