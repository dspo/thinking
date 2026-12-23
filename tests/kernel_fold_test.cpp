#include <cstdio>
#include <filesystem>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "kernel/commit/builder.h"
#include "kernel/commit/ops.h"
#include "kernel/common/hash.h"
#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/log/format.h"
#include "kernel/log/reader.h"
#include "kernel/log/writer.h"
#include "kernel/state/apply.h"
#include "kernel/state/fold.h"

using thinking::kernel::applyCommit;
using thinking::kernel::arrayOf;
using thinking::kernel::canonicalState;
using thinking::kernel::CommitBuilder;
using thinking::kernel::createSessionDir;
using thinking::kernel::deserializeState;
using thinking::kernel::DocOp;
using thinking::kernel::EffectOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Error;
using thinking::kernel::fold;
using thinking::kernel::Json;
using thinking::kernel::LogCommit;
using thinking::kernel::LogHeader;
using thinking::kernel::LogReader;
using thinking::kernel::LogWriter;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::parseOps;
using thinking::kernel::RecipeOp;
using thinking::kernel::SessionState;
using thinking::kernel::SignalOp;
using thinking::kernel::stateFromJson;
using thinking::kernel::stateHash;
using thinking::kernel::stateToJson;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;
using thinking::kernel::xxh3_hex;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static Json userBody(const std::string &text) {
    return objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
}

static std::string tempDir(const std::string &tag) {
    const auto dir = std::filesystem::temp_directory_path() / ("thinking-fold-test-" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir.string();
}

static Op entryOp(const std::string &text) {
    EntryOp op;
    op.kind = "user";
    op.body = userBody(text);
    return Op{op};
}

static RecipeOp recipeFor(const SessionState &state, int value) {
    RecipeOp op;
    op.model = "m";
    op.provider = "p";
    op.wire = "anthropic-messages";
    op.effort = "low";
    op.sections =
        arrayOf({objectOf({{"name", Json("preamble")}, {"hash", Json("0000000000000001")}})});
    op.tools = arrayOf({});
    op.toolDeltas = arrayOf({});
    op.cacheBreakpoints = arrayOf({});
    if (state.head) op.contextHead = state.head;
    op.registrySnapshot = arrayOf({objectOf({{"name", Json("coding")},
                                             {"version", Json("1.0.0")},
                                             {"hash", Json(std::string(64, 'b'))}})});
    const std::string hash = xxh3_hex("recipe-" + std::to_string(value));
    op.bodyHash = hash;
    op.url = "https://example.invalid/" + std::to_string(value);
    op.headers = arrayOf({Json("content-type: application/json")});
    return op;
}

static void testEmptyAndSerialization() {
    SessionState empty;
    const std::string canonicalEmpty =
        R"({"counters":{},"docs":{},"effects":{},"entries":{},"entryOrder":[],"head":null,"recipes":{},"seq":0,"signals":{},"tasks":{}})";
    check(canonicalState(empty) == canonicalEmpty, "fold.empty_canonical_shape");
    check(stateHash(empty) == "b95be8547ea70eaf", "fold.empty_state_hash_vector");
    check(stateHash(empty) == xxh3_hex(canonicalEmpty), "fold.empty_state_hash_formula");
    auto round = deserializeState(canonicalState(empty));
    check(round.has_value() && canonicalState(*round) == canonicalEmpty,
          "fold.empty_deserialize_roundtrip");

    // Fold an empty log.
    auto folded = fold({});
    check(folded.has_value() && folded->seq == 0 && !folded->head, "fold.empty_log");
}

static void testFoldAllOps() {
    SessionState state;
    std::uint64_t seq = 1;

    EntryOp entry;
    entry.kind = "user";
    entry.body = userBody("hi");
    check(applyCommit(&state, seq++, {Op{entry}}).has_value(), "fold.apply.entry");

    DocOp doc{"meta", 1, objectOf({{"title", Json("t1")}})};
    check(applyCommit(&state, seq++, {Op{doc}}).has_value(), "fold.apply.doc1");
    doc.value = objectOf({{"title", Json("t2")}});
    check(applyCommit(&state, seq++, {Op{doc}}).has_value(), "fold.apply.doc2");
    check(state.docs.at("meta").value.find("title")->asString() == "t2", "fold.doc.latest_wins");

    TaskOp create;
    create.type = "create";
    create.id = taskId(seq, 0);
    create.name = "generation";
    create.version = "1.0.0";
    create.phase = "prepare";
    const std::string tid = create.id;
    check(applyCommit(&state, seq++, {Op{create}}).has_value(), "fold.apply.task_create");
    TaskOp start{"start", tid, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    check(applyCommit(&state, seq++, {Op{start}}).has_value(), "fold.apply.task_start");
    TaskOp wait{"wait", tid, {}, {}, {}, {}, {}, {}, {"signal:demo"}, {}, {}, {}, {}};
    check(applyCommit(&state, seq++, {Op{wait}}).has_value(), "fold.apply.task_wait");
    check(state.tasks.at(tid).status == "waiting" && state.tasks.at(tid).attempt == 1,
          "fold.task.status_attempt");

    EffectOp intent;
    intent.phase = "intent";
    intent.key = tid + ":run:0";
    intent.cls = "atMostOnce";
    intent.kind = "process.exec";
    intent.hasArgs = true;
    intent.args = objectOf({{"command", Json("echo hi")}});
    check(applyCommit(&state, seq++, {Op{intent}}).has_value(), "fold.apply.effect_intent");
    EffectOp result;
    result.phase = "result";
    result.key = intent.key;
    result.ok = true;
    result.hasValue = true;
    result.value = objectOf({{"exitCode", Json(0)}});
    check(applyCommit(&state, seq++, {Op{result}}).has_value(), "fold.apply.effect_result");
    const auto effectResult = state.effects.at(intent.key).result;
    check(effectResult && effectResult->ok, "fold.effect.result");

    SignalOp signal{"demo:key", "demo", 1, objectOf({{"n", Json(7)}})};
    check(applyCommit(&state, seq++, {Op{signal}}).has_value(), "fold.apply.signal");
    signal.value = objectOf({{"n", Json(9)}});
    check(applyCommit(&state, seq++, {Op{signal}}).has_value(), "fold.apply.signal_overwrite");
    check(state.signals.at("demo:key").value.find("n")->asInt() == 9, "fold.signal.latest_wins");

    RecipeOp recipe = recipeFor(state, 1);
    recipe.contextHead = state.head;
    auto recipeInfo = applyCommit(&state, seq++, {Op{recipe}});
    check(recipeInfo.has_value() && recipeInfo->recipeId == "r-" + std::to_string(seq - 1) + "-0",
          "fold.apply.recipe");
    const std::string rid = recipeInfo->recipeId;
    check(state.recipes.contains(rid) && state.recipes.at(rid).provider == "p",
          "fold.recipe.record");

    auto json = stateToJson(state);
    auto parsed = stateFromJson(json);
    check(parsed.has_value(), "fold.state_from_json");
    if (parsed) {
        check(canonicalState(*parsed) == canonicalState(state), "fold.roundtrip_canonical_equal");
        check(stateHash(*parsed) == stateHash(state), "fold.roundtrip_hash_equal");
        check(parsed->recipes.at(rid).contextHead == state.recipes.at(rid).contextHead,
              "fold.roundtrip_recipe_context_head");
    }
    auto textRound = deserializeState(canonicalState(state));
    check(textRound.has_value() && canonicalState(*textRound) == canonicalState(state),
          "fold.deserialize_text_roundtrip");
}

static std::vector<LogCommit> makeCommits(const std::string &dir) {
    auto writer = LogWriter::open(dir, thinking::kernel::LogConfig{1U << 20U, false});
    if (!writer) return {};
    CommitBuilder builder(**writer, SessionState{}, [] { return 1700000000000LL; });
    std::seed_seq seed{12345U};
    std::mt19937 rng(seed);
    std::string taskIdValue;
    std::string status;
    for (int i = 0; i < 60; ++i) {
        std::vector<Op> ops;
        const std::uint64_t seq = builder.state().seq + 1;
        const int choice = static_cast<int>(rng() % 7U);
        if (choice == 0) {
            ops.push_back(entryOp("entry-" + std::to_string(i)));
        } else if (choice == 1) {
            DocOp doc{"x.prop", 1, objectOf({{"i", Json(i)}})};
            ops.emplace_back(doc);
        } else if (choice == 2) {
            SignalOp signal;
            signal.key = "sig:" + std::to_string(i % 3);
            signal.name = "test";
            signal.version = 1;
            signal.value = objectOf({{"i", Json(i)}});
            ops.emplace_back(signal);
        } else if (choice == 3) {
            EffectOp result;
            result.phase = "result";
            result.key = "k:" + std::to_string(i);
            result.ok = (i % 2) == 0;
            if (result.ok) {
                result.hasValue = true;
                result.value = objectOf({{"v", Json(i)}});
            } else {
                result.error = "boom";
                result.uncertain = (i % 3) == 0;
            }
            ops.emplace_back(result);
        } else if (choice == 4) {
            RecipeOp recipe = recipeFor(builder.state(), i);
            ops.emplace_back(recipe);
        } else {
            if (taskIdValue.empty() || status == "done" || status == "failed") {
                TaskOp create;
                create.type = "create";
                create.id = taskId(seq, 0);
                create.name = "generation";
                create.version = "1.0.0";
                create.phase = "prepare";
                taskIdValue = create.id;
                status = "pending";
                ops.emplace_back(create);
            } else if (status == "pending") {
                TaskOp start;
                start.type = "start";
                start.id = taskIdValue;
                status = "running";
                ops.emplace_back(start);
            } else if (status == "running") {
                const int next = static_cast<int>(rng() % 4U);
                if (next == 0) {
                    TaskOp wait{"wait", taskIdValue,     {}, {}, {}, {}, {},
                                {},     {"signal:demo"}, {}, {}, {}, {}};
                    status = "waiting";
                    ops.emplace_back(wait);
                } else if (next == 1) {
                    TaskOp sleep;
                    sleep.type = "sleep";
                    sleep.id = taskIdValue;
                    sleep.until = 1700000000000LL + i;
                    status = "sleeping";
                    ops.emplace_back(sleep);
                } else if (next == 2) {
                    TaskOp completing;
                    completing.type = "completing";
                    completing.id = taskIdValue;
                    status = "completing";
                    ops.emplace_back(completing);
                } else {
                    TaskOp fail;
                    fail.type = "fail";
                    fail.id = taskIdValue;
                    fail.error = "aborted";
                    fail.errorKind = "failed";
                    status = "failed";
                    ops.emplace_back(fail);
                }
            } else if (status == "waiting" || status == "sleeping") {
                TaskOp fail;
                fail.type = "fail";
                fail.id = taskIdValue;
                fail.error = "aborted";
                status = "failed";
                ops.emplace_back(fail);
            } else if (status == "completing") {
                TaskOp done;
                done.type = "done";
                done.id = taskIdValue;
                status = "done";
                ops.emplace_back(done);
            } else {
                ops.push_back(entryOp("fallback-" + std::to_string(i)));
            }
        }
        auto result = builder.commit(std::move(ops));
        if (!result) {
            std::printf("DEBUG generator failed seq=%llu choice=%d err=%s\n",
                        static_cast<unsigned long long>(seq), choice, result.error().code.c_str());
            return {};
        }
    }
    const auto &state = builder.state();
    const std::string expectedHash = stateHash(state);
    (**writer).close();
    auto reader = LogReader::openReadOnly(dir);
    if (!reader) return {};
    auto folded = fold(reader->commits());
    if (!folded || canonicalState(*folded) != canonicalState(state)) {
        std::printf("DEBUG folded mismatch\n");
        return {};
    }
    if (stateHash(*folded) != expectedHash) return {};
    return reader->commits();
}

static void testPropertyAndPartitions() {
    const std::string dir = tempDir("property");
    check(createSessionDir(dir, LogHeader{1, "0190f0e0-0000-7000-8000-000000000001", 1700000000000})
              .has_value(),
          "fold.property.session");
    auto commits = makeCommits(dir);
    check(!commits.empty(), "fold.property.generated_log");
    if (commits.empty()) return;
    auto full = fold(commits);
    check(full.has_value(), "fold.property.full_fold");
    if (!full) return;
    auto fullAgain = fold(commits);
    check(fullAgain.has_value() && canonicalState(*fullAgain) == canonicalState(*full),
          "fold.property.deterministic_twice");

    bool partitionsOk = true;
    for (const std::size_t split :
         {std::size_t{1}, std::size_t{7}, std::size_t{19}, std::size_t{40}}) {
        if (split >= commits.size()) continue;
        std::vector<LogCommit> head(commits.begin(),
                                    commits.begin() + static_cast<std::ptrdiff_t>(split));
        auto mid = fold(head);
        if (!mid) {
            partitionsOk = false;
            break;
        }
        auto round = deserializeState(canonicalState(*mid));
        if (!round || canonicalState(*round) != canonicalState(*mid)) {
            partitionsOk = false;
            break;
        }
        SessionState continued = *round;
        for (std::size_t i = split; i < commits.size(); ++i) {
            auto ops = parseOps(commits[i].ops);
            if (!ops || !applyCommit(&continued, commits[i].seq, *ops)) {
                partitionsOk = false;
                break;
            }
        }
        if (!partitionsOk || canonicalState(continued) != canonicalState(*full)) {
            partitionsOk = false;
            break;
        }
    }
    check(partitionsOk, "fold.property.any_split_snapshot_continue_equal");
}

static void testInvalid() {
    LogCommit bad;
    bad.seq = 1;
    bad.ops = arrayOf({objectOf({{"op", Json("mystery")}})});
    auto folded = fold({bad});
    check(!folded.has_value() && folded.error().code == "unsupported_op",
          "fold.invalid.unknown_op_fail_closed");

    LogCommit missing;
    missing.seq = 2;
    missing.ops = arrayOf({});
    auto gap = fold({missing});
    check(!gap.has_value() && gap.error().code == "log_corrupt",
          "fold.invalid.seq_gap_fail_closed");

    LogCommit docBad;
    docBad.seq = 1;
    docBad.ops = arrayOf({objectOf(
        {{"op", Json("doc")}, {"name", Json("meta")}, {"v", Json(2)}, {"value", Json::object()}})});
    auto docResult = fold({docBad});
    check(!docResult.has_value() && docResult.error().code == "doc_version_unsupported",
          "fold.invalid.doc_version_fail_closed");

    auto badJson = stateFromJson(Json("not object"));
    check(!badJson.has_value() && badJson.error().code == "log_corrupt",
          "fold.invalid.state_not_object");
}

int main() {
    testEmptyAndSerialization();
    testFoldAllOps();
    testPropertyAndPartitions();
    testInvalid();
    return g_fail == 0 ? 0 : 1;
}
