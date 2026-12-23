#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "kernel/common/json.h"
#include "kernel/effect/journal.h"
#include "kernel/state/apply.h"

using thinking::kernel::applyCommit;
using thinking::kernel::EffectCallOptions;
using thinking::kernel::EffectCallResult;
using thinking::kernel::EffectExecution;
using thinking::kernel::EffectJournal;
using thinking::kernel::EffectKeySequence;
using thinking::kernel::EffectOp;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::OnUncertain;
using thinking::kernel::Op;
using thinking::kernel::parseEffectKey;
using thinking::kernel::ReplayClass;
using thinking::kernel::SessionState;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

struct JournalEnv {
    SessionState state;
    std::vector<std::vector<Op>> commits;
    int performCalls = 0;
    int intentSeenBeforePerform = 0;
    bool performSawIntent = false;
    EffectExecution nextExecution{true, Json("ok"), ""};

    std::expected<void, Error> commit(std::vector<Op> ops) {
        commits.push_back(ops);
        auto applied = applyCommit(&state, state.seq + 1, ops);
        if (!applied) return std::unexpected(applied.error());
        return {};
    }

    EffectJournal makeJournal() {
        return EffectJournal(
            &state, [this](std::vector<Op> ops) { return this->commit(std::move(ops)); },
            [this](const std::string &, const Json &, const std::string &) {
                ++performCalls;
                performSawIntent = state.effects.contains("t-1-0:run:0") &&
                                   state.effects.at("t-1-0:run:0").hasIntent;
                if (performSawIntent) ++intentSeenBeforePerform;
                return nextExecution;
            });
    }

    void seedIntent(const std::string &key, const std::string &cls, const std::string &kind,
                    const Json &args = objectOf({{"x", Json(1)}})) {
        EffectOp intent;
        intent.phase = "intent";
        intent.key = key;
        intent.cls = cls;
        intent.kind = kind;
        intent.hasArgs = true;
        intent.args = args;
        check(commit({Op{intent}}).has_value(), "effect.setup.intent");
    }
};

static void testKeys() {
    auto parsed = parseEffectKey("t-3-0:run:12");
    check(parsed.has_value() && parsed->taskId == "t-3-0" && parsed->phase == "run" &&
              parsed->ordinal == 12,
          "effect.key.parse_ok");
    check(!parseEffectKey("t-3-0:run").has_value(), "effect.key.parse_missing_part");
    check(!parseEffectKey("t-3-0:run:1:2").has_value(), "effect.key.parse_extra_part");
    check(!parseEffectKey(":run:0").has_value(), "effect.key.parse_empty_task");
    check(!parseEffectKey("t:run:").has_value(), "effect.key.parse_empty_ordinal");
    check(!parseEffectKey("t:run:-1").has_value(), "effect.key.parse_negative_ordinal");
    check(!parseEffectKey("t:run:abc").has_value(), "effect.key.parse_nondigit_ordinal");
    check(std::string(thinking::kernel::replayClassName(ReplayClass::AtMostOnce)) == "atMostOnce",
          "effect.class.name_at_most_once");
    check(thinking::kernel::parseReplayClass("idempotent") == ReplayClass::Idempotent,
          "effect.class.parse_idempotent");

    EffectKeySequence sequence("t-1-0", "run");
    check(sequence.next() == "t-1-0:run:0", "effect.sequence.first");
    check(sequence.next() == "t-1-0:run:1", "effect.sequence.second");
    check(sequence.ordinal() == 2, "effect.sequence.ordinal");
    sequence.reset();
    check(sequence.next() == "t-1-0:run:0", "effect.sequence.reset");
}

static void testPureIdempotentHitAndFailure() {
    JournalEnv env;
    auto journal = env.makeJournal();
    env.nextExecution = EffectExecution{true, objectOf({{"content", Json("hello")}}), ""};
    auto first = journal.call("t-1-0:run:0", "fs.read", objectOf({{"path", Json("/x")}}));
    check(first.has_value() && first->ok && first->executed && !first->hit && !first->uncertain,
          "effect.pure.execute");
    check(env.performCalls == 1 && env.state.effects.contains("t-1-0:run:0") &&
              env.state.effects.at("t-1-0:run:0").result.has_value(),
          "effect.pure.result_recorded");
    const auto stored = env.state.effects.at("t-1-0:run:0").result;
    check(stored && stored->ok && stored->at > 0, "effect.pure.journal_result");
    auto second = journal.call("t-1-0:run:0", "fs.read", objectOf({{"path", Json("/x")}}));
    check(second.has_value() && second->ok && second->hit && !second->executed &&
              env.performCalls == 1,
          "effect.pure.hit_no_execute");
    check(second && second->value.find("content") &&
              second->value.find("content")->asString() == "hello",
          "effect.pure.hit_value");

    env.nextExecution = EffectExecution{false, Json(), "boom"};
    auto failed = journal.call("t-1-0:run:1", "fs.read", Json::object());
    check(failed.has_value() && !failed->ok && failed->executed && failed->error == "boom",
          "effect.pure.failure_result");
    const auto failedStored = env.state.effects.at("t-1-0:run:1").result;
    check(failedStored && !failedStored->ok && failedStored->error == "boom",
          "effect.pure.failure_recorded");
    const int callsBefore = env.performCalls;
    auto failedHit = journal.call("t-1-0:run:1", "fs.read", Json::object());
    check(failedHit.has_value() && !failedHit->ok && failedHit->hit && failedHit->error == "boom" &&
              env.performCalls == callsBefore,
          "effect.pure.failure_hit_not_retried");

    EffectCallOptions idem;
    idem.cls = ReplayClass::Idempotent;
    env.nextExecution = EffectExecution{true, Json(42), ""};
    auto idemFirst = journal.call("t-1-0:run:2", "net.fetch", Json::object(), idem);
    auto idemSecond = journal.call("t-1-0:run:2", "net.fetch", Json::object(), idem);
    check(idemFirst.has_value() && idemFirst->executed && idemSecond.has_value() &&
              idemSecond->hit && !idemSecond->executed,
          "effect.idempotent.hit");
}

static void testAtMostOnceSuccessAndReplay() {
    JournalEnv env;
    auto journal = env.makeJournal();
    EffectCallOptions opts;
    opts.cls = ReplayClass::AtMostOnce;
    env.nextExecution = EffectExecution{true, objectOf({{"exitCode", Json(0)}}), ""};
    auto result =
        journal.call("t-1-0:run:0", "process.exec", objectOf({{"command", Json("echo hi")}}), opts);
    check(result.has_value() && result->ok && result->executed && env.performCalls == 1,
          "effect.at_most_once.execute");
    check(env.commits.size() == 2, "effect.at_most_once.intent_and_result_separate_commits");
    if (env.commits.size() == 2) {
        const auto &intentOps = env.commits[0];
        const auto &resultOps = env.commits[1];
        check(intentOps.size() == 1 && std::holds_alternative<EffectOp>(intentOps[0]) &&
                  std::get<EffectOp>(intentOps[0]).phase == "intent" &&
                  std::get<EffectOp>(intentOps[0]).cls == "atMostOnce",
              "effect.at_most_once.intent_first");
        check(resultOps.size() == 1 && std::holds_alternative<EffectOp>(resultOps[0]) &&
                  std::get<EffectOp>(resultOps[0]).phase == "result" &&
                  std::get<EffectOp>(resultOps[0]).ok,
              "effect.at_most_once.result_second");
    }
    const auto &record = env.state.effects.at("t-1-0:run:0");
    check(record.hasIntent && record.cls == "atMostOnce" && record.kind == "process.exec" &&
              record.args.find("command") && record.result.has_value(),
          "effect.at_most_once.record_fields");
    auto replay =
        journal.call("t-1-0:run:0", "process.exec", objectOf({{"command", Json("echo hi")}}), opts);
    check(replay.has_value() && replay->hit && replay->ok && env.performCalls == 1 &&
              env.commits.size() == 2,
          "effect.at_most_once.replay_hit_no_execute");
}

static void testUncertainThreeBranches() {
    // Ask (default) branch.
    {
        JournalEnv env;
        env.seedIntent("t-1-0:run:0", "atMostOnce", "process.exec");
        auto journal = env.makeJournal();
        auto result = journal.call("t-1-0:run:0", "process.exec", Json::object());
        check(result.has_value() && !result->ok && result->uncertain && !result->skipped &&
                  !result->executed && env.performCalls == 0,
              "effect.uncertain.ask_first_class");
        check(result && result->error == "effect_uncertain", "effect.uncertain.ask_error");
        const auto stored = env.state.effects.at("t-1-0:run:0").result;
        check(stored && !stored->ok && stored->uncertain && stored->error == "effect_uncertain",
              "effect.uncertain.ask_recorded");
        const auto commitsAfter = env.commits.size();
        auto replay = journal.call("t-1-0:run:0", "process.exec", Json::object());
        check(replay.has_value() && replay->hit && replay->uncertain && !replay->ok &&
                  env.performCalls == 0 && env.commits.size() == commitsAfter,
              "effect.uncertain.ask_replay_hit");
    }
    // Skip branch.
    {
        JournalEnv env;
        env.seedIntent("t-1-0:run:0", "atMostOnce", "process.exec");
        auto journal = env.makeJournal();
        EffectCallOptions opts;
        opts.onUncertain = OnUncertain::Skip;
        auto result = journal.call("t-1-0:run:0", "process.exec", Json::object(), opts);
        check(result.has_value() && !result->ok && result->uncertain && result->skipped &&
                  !result->executed && env.performCalls == 0,
              "effect.uncertain.skip_result");
        const auto stored = env.state.effects.at("t-1-0:run:0").result;
        check(stored && stored->uncertain && stored->error == "uncertain_skipped",
              "effect.uncertain.skip_recorded");
        auto replay = journal.call("t-1-0:run:0", "process.exec", Json::object());
        check(replay.has_value() && replay->hit && replay->skipped && replay->uncertain,
              "effect.uncertain.skip_replay");
    }
    // Retry on atMostOnce is rejected.
    {
        JournalEnv env;
        env.seedIntent("t-1-0:run:0", "atMostOnce", "process.exec");
        auto journal = env.makeJournal();
        EffectCallOptions opts;
        opts.onUncertain = OnUncertain::Retry;
        const auto commitsBefore = env.commits.size();
        auto result = journal.call("t-1-0:run:0", "process.exec", Json::object(), opts);
        check(!result.has_value() && result.error().code == "invalid_retry_on_at_most_once",
              "effect.uncertain.retry_at_most_once_rejected");
        check(env.performCalls == 0 && env.commits.size() == commitsBefore &&
                  !env.state.effects.at("t-1-0:run:0").result.has_value(),
              "effect.uncertain.retry_rejected_no_side_effect");
    }
    // Retry on idempotent-class intent executes and commits result.
    {
        JournalEnv env;
        env.seedIntent("t-1-0:run:0", "idempotent", "net.fetch");
        auto journal = env.makeJournal();
        EffectCallOptions opts;
        opts.onUncertain = OnUncertain::Retry;
        env.nextExecution = EffectExecution{true, objectOf({{"status", Json(200)}}), ""};
        auto result = journal.call("t-1-0:run:0", "net.fetch", Json::object(), opts);
        check(result.has_value() && result->ok && result->executed && env.performCalls == 1,
              "effect.uncertain.retry_idempotent_executes");
        const auto stored = env.state.effects.at("t-1-0:run:0").result;
        check(stored && stored->ok, "effect.uncertain.retry_idempotent_result_committed");
    }
}

static void testOrdinalReplaySequence() {
    JournalEnv env;
    auto journal = env.makeJournal();
    env.nextExecution = EffectExecution{true, Json(1), ""};
    EffectKeySequence sequence("t-1-0", "run");
    const std::string k0 = sequence.next();
    const std::string k1 = sequence.next();
    const std::string k2 = sequence.next();
    check(k0 == "t-1-0:run:0" && k1 == "t-1-0:run:1" && k2 == "t-1-0:run:2",
          "effect.sequence.keys");
    auto r0 = journal.call(k0, "pure.a", Json::object());
    auto r1 = journal.call(k1, "pure.b", Json::object());
    auto r2 = journal.call(k2, "pure.c", Json::object());
    check(r0 && r1 && r2 && env.performCalls == 3, "effect.sequence.first_pass_executes");
    EffectKeySequence replay("t-1-0", "run");
    const int callsBefore = env.performCalls;
    auto again0 = journal.call(replay.next(), "pure.a", Json::object());
    auto again1 = journal.call(replay.next(), "pure.b", Json::object());
    auto again2 = journal.call(replay.next(), "pure.c", Json::object());
    check(again0 && again1 && again2 && again0->hit && again1->hit && again2->hit &&
              env.performCalls == callsBefore,
          "effect.sequence.replay_hits_do_not_execute");
}

int main() {
    testKeys();
    testPureIdempotentHitAndFailure();
    testAtMostOnceSuccessAndReplay();
    testUncertainThreeBranches();
    testOrdinalReplaySequence();
    return g_fail == 0 ? 0 : 1;
}
