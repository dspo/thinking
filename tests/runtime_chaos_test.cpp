#include <signal.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/effect/journal.h"
#include "kernel/log/open.h"
#include "kernel/state/apply.h"
#include "runtime/js/pool.h"
#include "support/chaos.h"

using thinking::kernel::createSessionDir;
using thinking::kernel::EffectCallOptions;
using thinking::kernel::EffectExecution;
using thinking::kernel::EffectJournal;
using thinking::kernel::EntryOp;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::LogHeader;
using thinking::kernel::OnUncertain;
using thinking::kernel::Op;
using thinking::kernel::ReplayClass;
using thinking::kernel::Session;
using thinking::runtime::js::JsPool;
using thinking::runtime::js::JsStepRequest;
using thinking::test::runInChild;
using thinking::test::setChaosPoint;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string tempSessionDir(const std::string &tag) {
    const auto dir = std::filesystem::temp_directory_path() / ("thinking-runtime-chaos-" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = std::filesystem::weakly_canonical(dir).string();
    check(
        createSessionDir(path, LogHeader{1, "0190f0e0-0000-7000-8000-000000000051", 1700000000000})
            .has_value(),
        "runtime_chaos.setup.header");
    return path;
}

static Json userBody(const std::string &text) {
    return thinking::kernel::objectOf(
        {{"message",
          thinking::kernel::objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
}

static void testCommitChaosWithRuntimeStep() {
    for (const std::string point : {"before_commit", "write_half", "after_commit"}) {
        const std::string dir = tempSessionDir("commit-" + point);
        const auto child = runInChild([&dir, &point] {
            setChaosPoint(point.c_str());
            auto session = Session::openWritable(dir);
            if (!session) ::_exit(2);
            JsPool pool;
            JsStepRequest request;
            request.taskId = "t-1-0";
            request.sessionId = "s";
            request.phase = "run";
            request.script =
                "ctx.appendEntry('user', {message:{role:'user',content:'step-draft'}});"
                "return {kind:'done', result:{ok:true}};";
            auto step = pool.runStep(request);
            if (!step) ::_exit(3);
            std::vector<Op> ops;
            for (const auto &draft : step->draftOps) ops.push_back(draft);
            if (ops.empty()) ::_exit(4);
            auto committed = session->commit(std::move(ops));
            if (!committed) ::_exit(5);
            ::_exit(0);
        });
        check(child.exited && child.exitCode == 137, "runtime_chaos.commit.killed_137");
        auto ro = Session::openReadOnly(dir);
        check(ro.has_value() && (ro->state().seq == 0 || ro->state().seq == 1),
              "runtime_chaos.commit.reopen_prefix_or_next");
        if (ro) {
            check(ro->state().entries.size() == ro->state().seq,
                  "runtime_chaos.commit.entry_atomic_with_commit");
        }
        auto rw = Session::openWritable(dir);
        check(rw.has_value(), "runtime_chaos.commit.reopen_writable");
        if (rw) {
            EntryOp recovery;
            recovery.kind = "user";
            recovery.body = userBody("recovered");
            auto committed = rw->commit({Op{recovery}});
            check(committed.has_value() && committed->seq == (ro ? ro->state().seq + 1 : 1),
                  "runtime_chaos.commit.recovery_continues_seq");
        }
        std::filesystem::remove_all(dir);
    }
}

static void testEffectIntentKillUncertain() {
    const std::string dir = tempSessionDir("effect");
    int effectRuns = 0;
    const auto child = runInChild([&dir] {
        setChaosPoint("mid_effect_after_intent");
        auto session = Session::openWritable(dir);
        if (!session) ::_exit(2);
        EffectJournal journal(
            &session->mutableState(),
            [&session](std::vector<Op> ops) -> std::expected<void, Error> {
                auto committed = session->commit(std::move(ops));
                if (!committed) return std::unexpected(committed.error());
                return {};
            },
            [](const std::string &, const Json &, const std::string &) {
                return EffectExecution{true, Json("should-not-run"), ""};
            });
        EffectCallOptions options;
        options.cls = ReplayClass::AtMostOnce;
        auto result = journal.call("t-1-0:run:0", "process.exec", Json::object(), options);
        ::_exit(result ? 0 : 3);
    });
    check(child.exited && child.exitCode == 137, "runtime_chaos.effect.killed_after_intent");
    auto ro = Session::openReadOnly(dir);
    check(ro.has_value() && ro->state().effects.contains("t-1-0:run:0") &&
              ro->state().effects.at("t-1-0:run:0").hasIntent &&
              !ro->state().effects.at("t-1-0:run:0").result.has_value(),
          "runtime_chaos.effect.intent_without_result_on_disk");
    auto session = Session::openWritable(dir);
    check(session.has_value(), "runtime_chaos.effect.reopen_writable");
    if (session) {
        EffectJournal journal(
            &session->mutableState(),
            [&session](std::vector<Op> ops) -> std::expected<void, Error> {
                auto committed = session->commit(std::move(ops));
                if (!committed) return std::unexpected(committed.error());
                return {};
            },
            [&effectRuns](const std::string &, const Json &, const std::string &) {
                ++effectRuns;
                return EffectExecution{true, Json("should-not-run"), ""};
            });
        auto recovered = journal.call("t-1-0:run:0", "process.exec", Json::object());
        check(recovered.has_value() && !recovered->ok && recovered->uncertain &&
                  !recovered->executed && effectRuns == 0,
              "runtime_chaos.effect.uncertain_not_retried");
        const auto effectResult = session->state().effects.at("t-1-0:run:0").result;
        check(effectResult && effectResult->uncertain,
              "runtime_chaos.effect.uncertain_result_recorded");
    }
    std::filesystem::remove_all(dir);
}

static void testEffectResultNotCommittedKill() {
    const std::string dir = tempSessionDir("effect-result");
    int childPerformRuns = 0;
    const auto child = runInChild([&dir] {
        setChaosPoint("mid_effect_before_result_commit");
        auto session = Session::openWritable(dir);
        if (!session) ::_exit(2);
        EffectJournal journal(
            &session->mutableState(),
            [&session](std::vector<Op> ops) -> std::expected<void, Error> {
                auto committed = session->commit(std::move(ops));
                if (!committed) return std::unexpected(committed.error());
                return {};
            },
            [](const std::string &, const Json &, const std::string &) {
                return EffectExecution{true, Json("performed-before-kill"), ""};
            });
        EffectCallOptions options;
        options.cls = ReplayClass::AtMostOnce;
        auto result = journal.call("t-1-0:run:1", "process.exec", Json::object(), options);
        ::_exit(result ? 0 : 3);
    });
    check(child.exited && child.exitCode == 137,
          "runtime_chaos.effect_result.killed_before_result_commit");
    auto ro = Session::openReadOnly(dir);
    check(ro.has_value() && ro->state().effects.contains("t-1-0:run:1") &&
              ro->state().effects.at("t-1-0:run:1").hasIntent &&
              !ro->state().effects.at("t-1-0:run:1").result.has_value(),
          "runtime_chaos.effect_result.intent_only_on_disk");
    auto session = Session::openWritable(dir);
    check(session.has_value(), "runtime_chaos.effect_result.reopen_writable");
    if (session) {
        EffectJournal journal(
            &session->mutableState(),
            [&session](std::vector<Op> ops) -> std::expected<void, Error> {
                auto committed = session->commit(std::move(ops));
                if (!committed) return std::unexpected(committed.error());
                return {};
            },
            [&childPerformRuns](const std::string &, const Json &, const std::string &) {
                ++childPerformRuns;
                return EffectExecution{true, Json("should-not-retry"), ""};
            });
        auto recovered = journal.call("t-1-0:run:1", "process.exec", Json::object());
        check(recovered.has_value() && !recovered->ok && recovered->uncertain &&
                  !recovered->executed && childPerformRuns == 0,
              "runtime_chaos.effect_result.at_most_once_uncertain_not_retried");
    }
    std::filesystem::remove_all(dir);
}

static void testEffectPureIdempotentRetry() {
    for (const ReplayClass cls : {ReplayClass::Pure, ReplayClass::Idempotent}) {
        const std::string dir =
            tempSessionDir(cls == ReplayClass::Pure ? "effect-pure" : "effect-idempotent");
        const auto child = runInChild([&dir, cls] {
            setChaosPoint("mid_effect_before_result_commit");
            auto session = Session::openWritable(dir);
            if (!session) ::_exit(2);
            EffectJournal journal(
                &session->mutableState(),
                [&session](std::vector<Op> ops) -> std::expected<void, Error> {
                    auto committed = session->commit(std::move(ops));
                    if (!committed) return std::unexpected(committed.error());
                    return {};
                },
                [](const std::string &, const Json &, const std::string &) {
                    return EffectExecution{true, Json("child"), ""};
                });
            EffectCallOptions options;
            options.cls = cls;
            auto result = journal.call("t-1-2:run:0", "fs.read", Json::object(), options);
            ::_exit(result ? 0 : 3);
        });
        check(child.exited && child.exitCode == 137,
              "runtime_chaos.effect_retry.killed_before_result_commit");
        auto ro = Session::openReadOnly(dir);
        check(ro.has_value() && !ro->state().effects.contains("t-1-2:run:0"),
              "runtime_chaos.effect_retry.no_result_on_disk_after_kill");
        auto session = Session::openWritable(dir);
        check(session.has_value(), "runtime_chaos.effect_retry.reopen_writable");
        if (session) {
            int performRuns = 0;
            EffectJournal journal(
                &session->mutableState(),
                [&session](std::vector<Op> ops) -> std::expected<void, Error> {
                    auto committed = session->commit(std::move(ops));
                    if (!committed) return std::unexpected(committed.error());
                    return {};
                },
                [&performRuns](const std::string &, const Json &, const std::string &) {
                    ++performRuns;
                    return EffectExecution{true, Json("retried"), ""};
                });
            EffectCallOptions options;
            options.cls = cls;
            auto recovered = journal.call("t-1-2:run:0", "fs.read", Json::object(), options);
            check(recovered.has_value() && recovered->ok && recovered->executed &&
                      performRuns == 1 && recovered->value.asString() == "retried",
                  "runtime_chaos.effect_retry.pure_idempotent_retried");
            const auto stored = session->state().effects.at("t-1-2:run:0").result;
            check(stored && stored->ok && stored->value.asString() == "retried",
                  "runtime_chaos.effect_retry.result_recorded");
        }
        std::filesystem::remove_all(dir);
    }
}

static void testKillDuringStepExecution() {
    const std::string dir = tempSessionDir("step");
    {
        auto session = Session::openWritable(dir);
        check(session.has_value(), "runtime_chaos.step.setup_open");
        if (session) {
            EntryOp entry;
            entry.kind = "user";
            entry.body = userBody("before");
            check(session->commit({Op{entry}}).has_value(), "runtime_chaos.step.setup_commit");
        }
    }
    const pid_t pid = ::fork();
    check(pid >= 0, "runtime_chaos.step.fork");
    if (pid == 0) {
        JsPool pool;
        JsStepRequest request;
        request.taskId = "t-2-0";
        request.phase = "run";
        request.script = "while (true) {}";
        auto stepResult = pool.runStep(request);
        ::_exit(stepResult ? 0 : 1);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    ::kill(pid, SIGKILL);
    int status = 0;
    check(::waitpid(pid, &status, 0) == pid && WIFSIGNALED(status),
          "runtime_chaos.step.killed_mid_execution");
    auto ro = Session::openReadOnly(dir);
    check(ro.has_value() && ro->state().seq == 1 && ro->state().entries.size() == 1,
          "runtime_chaos.step.no_partial_state");
    auto session = Session::openWritable(dir);
    check(session.has_value(), "runtime_chaos.step.reopen_writable");
    if (session) {
        EntryOp entry;
        entry.kind = "user";
        entry.body = userBody("after-kill");
        auto committed = session->commit({Op{entry}});
        check(committed.has_value() && committed->seq == 2,
              "runtime_chaos.step.recovery_commit_seq2");
    }
    std::filesystem::remove_all(dir);
}

int main() {
    testCommitChaosWithRuntimeStep();
    testEffectIntentKillUncertain();
    testEffectResultNotCommittedKill();
    testEffectPureIdempotentRetry();
    testKillDuringStepExecution();
    return g_fail == 0 ? 0 : 1;
}
