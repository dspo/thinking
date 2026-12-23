#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "kernel/commit/builder.h"
#include "kernel/commit/ops.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/format.h"
#include "kernel/log/reader.h"
#include "kernel/log/writer.h"
#include "kernel/state/apply.h"

using thinking::kernel::applyCommit;
using thinking::kernel::arrayOf;
using thinking::kernel::CommitBuilder;
using thinking::kernel::CommitInfo;
using thinking::kernel::CommitOptions;
using thinking::kernel::createSessionDir;
using thinking::kernel::DocOp;
using thinking::kernel::EffectOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::LogConfig;
using thinking::kernel::LogHeader;
using thinking::kernel::LogReader;
using thinking::kernel::LogWriter;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::opToJson;
using thinking::kernel::parseOp;
using thinking::kernel::parseOps;
using thinking::kernel::RecipeOp;
using thinking::kernel::SessionState;
using thinking::kernel::SignalOp;
using thinking::kernel::TaskOp;
using thinking::kernel::validateOps;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string tempDir(const std::string &tag) {
    const auto dir = std::filesystem::temp_directory_path() / ("thinking-op-test-" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir.string();
}

static Json userEntry(const std::string &text) {
    return objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
}

static Op makeEntry(const std::string &text = "hello") {
    EntryOp op;
    op.kind = "user";
    op.body = userEntry(text);
    return Op{op};
}

static TaskOp taskCreate(const std::string &id, const std::string &name = "generation") {
    TaskOp op;
    op.type = "create";
    op.id = id;
    op.name = name;
    op.version = "1.0.0";
    op.phase = "prepare";
    return op;
}

static RecipeOp validRecipe() {
    RecipeOp op;
    op.model = "claude";
    op.provider = "anthropic";
    op.wire = "anthropic-messages";
    op.effort = "medium";
    op.sections =
        arrayOf({objectOf({{"name", Json("preamble")}, {"hash", Json("0123456789abcdef")}})});
    op.tools = arrayOf({objectOf({{"name", Json("Read")}, {"hash", Json("fedcba9876543210")}})});
    op.toolDeltas = arrayOf({});
    op.cacheBreakpoints = arrayOf({Json("system-end")});
    op.registrySnapshot = arrayOf({objectOf({{"name", Json("coding")},
                                             {"version", Json("1.0.0")},
                                             {"hash", Json(std::string(64, 'a'))}})});
    op.bodyHash = "0011223344556677";
    op.url = "https://example.invalid/v1/messages";
    op.headers = arrayOf({Json("content-type: application/json")});
    return op;
}

static std::string writeSession(const std::string &tag) {
    const std::string dir = tempDir(tag);
    check(createSessionDir(dir, LogHeader{1, "0190f0e0-0000-7000-8000-000000000001", 1700000000000})
              .has_value(),
          "op.session.create");
    return dir;
}

static void testEntryAndDoc() {
    const std::string dir = writeSession("entry-doc");
    auto writer = LogWriter::open(dir);
    check(writer.has_value(), "op.writer.open");
    CommitBuilder builder(**writer, SessionState{}, [] { return 1700000001000LL; });
    auto info1 = builder.commit({makeEntry("first")});
    check(info1.has_value() && info1->seq == 1 && info1->entryIds.size() == 1 &&
              info1->entryIds[0] == "e-1-0",
          "op.entry.derive_id_seq1");
    auto info2 = builder.commit({makeEntry("a"), makeEntry("b")});
    check(info2.has_value() && info2->seq == 2 && info2->entryIds.size() == 2 &&
              info2->entryIds[0] == "e-2-0" && info2->entryIds[1] == "e-2-1",
          "op.entry.two_entries_one_commit");
    check(builder.state().entries.contains("e-2-1") &&
              builder.state().entries.at("e-2-1").parentId == std::optional<std::string>("e-2-0") &&
              builder.state().head == std::optional<std::string>("e-2-1"),
          "op.entry.parent_defaults_to_current_head");
    // explicit parent older entry
    EntryOp child;
    child.kind = "user";
    child.body = userEntry("branch");
    child.parent = "e-1-0";
    auto info3 = builder.commit({Op{child}});
    check(info3.has_value() &&
              builder.state().entries.at("e-3-0").parentId == std::optional<std::string>("e-1-0"),
          "op.entry.explicit_parent");

    // invalid parent
    child.parent = "e-99-0";
    auto badParent = builder.commit({Op{child}});
    check(!badParent.has_value() && badParent.error().code == "invalid_op",
          "op.entry.missing_parent_rejected");
    check(builder.state().seq == 3, "op.failed_commit_does_not_consume_seq");

    // doc
    DocOp meta;
    meta.name = "meta";
    meta.v = 1;
    meta.value = objectOf({{"title", Json("first")}});
    auto docInfo = builder.commit({Op{meta}});
    check(docInfo.has_value() && builder.state().docs.at("meta").v == 1, "op.doc.meta_v1");
    meta.value = objectOf({{"title", Json("second")}});
    check(builder.commit({Op{meta}}).has_value(), "op.doc.latest_wins");
    check(builder.state().docs.at("meta").value.find("title")->asString() == "second",
          "op.doc.replaced_value");
    meta.v = 2;
    auto badDocV = builder.commit({Op{meta}});
    check(!badDocV.has_value() && badDocV.error().code == "doc_version_unsupported",
          "op.doc.v2_rejected");
    DocOp unknownDoc;
    unknownDoc.name = "unknown";
    unknownDoc.v = 1;
    unknownDoc.value = Json::object();
    check(!builder.commit({Op{unknownDoc}}).has_value(), "op.doc.unknown_name_rejected");
    DocOp ext;
    ext.name = "x.demo.state";
    ext.v = 2;
    ext.value = Json::object();
    auto extResult = builder.commit({Op{ext}});
    check(extResult.has_value() && builder.state().docs.at("x.demo.state").v == 2,
          "op.doc.extension_doc_ok");
    ext.v = 1;
    auto extChange = builder.commit({Op{ext}});
    check(!extChange.has_value() && extChange.error().code == "doc_version_unsupported",
          "op.doc.version_change_rejected");

    // parse unknown op / invalid types
    auto unsupported = parseOp(objectOf({{"op", Json("mystery")}}));
    check(!unsupported.has_value() && unsupported.error().code == "unsupported_op",
          "op.parse.unknown_op_unsupported");
    auto missingOp = parseOp(objectOf({{"foo", Json(1)}}));
    check(!missingOp.has_value() && missingOp.error().code == "unsupported_op",
          "op.parse.missing_op_unsupported");
    auto badKind =
        objectOf({{"op", Json("entry")}, {"kind", Json("bogus")}, {"body", Json::object()}});
    auto badKindParsed = parseOp(badKind);
    check(!badKindParsed.has_value() && badKindParsed.error().code == "invalid_op",
          "op.parse.bad_entry_kind");
    auto badBody = parseOp(
        objectOf({{"op", Json("entry")}, {"kind", Json("user")}, {"body", Json::object()}}));
    check(!badBody.has_value(), "op.parse.invalid_user_body");
    auto b64 =
        parseOp(objectOf({{"op", Json("entry")},
                          {"kind", Json("compaction")},
                          {"body", objectOf({{"summary", Json("s")}, {"head", Json("e-1-0")}})}}));
    check(b64.has_value(), "op.parse.compaction_body");
}

static void testTaskTransitions() {
    SessionState state;
    Op create{taskCreate("t-1-0")};
    auto applied = applyCommit(&state, 1, {create});
    check(applied.has_value() && applied->taskIds.size() == 1 && applied->taskIds[0] == "t-1-0",
          "op.task.create");
    check(state.tasks.at("t-1-0").status == "pending" && state.tasks.at("t-1-0").attempt == 0,
          "op.task.create_pending");

    auto taskOp = [](const std::string &type, const std::string &id) {
        TaskOp op;
        op.type = type;
        op.id = id;
        return op;
    };
    auto runOps = [&state](std::uint64_t seq, std::vector<Op> ops) {
        auto result = applyCommit(&state, seq, ops);
        return result.has_value();
    };

    check(!runOps(2, {Op{taskOp("start", "t-9-0")}}), "op.task.start_missing_rejected");
    check(runOps(2, {Op{taskOp("start", "t-1-0")}}), "op.task.start_ok");
    check(state.tasks.at("t-1-0").status == "running" && state.tasks.at("t-1-0").attempt == 1,
          "op.task.start_running_attempt1");
    check(!runOps(3, {Op{taskOp("start", "t-1-0")}}), "op.task.start_twice_rejected");

    auto wait = taskOp("wait", "t-1-0");
    wait.waitingOn = {"garbage"};
    check(!runOps(3, {Op{wait}}), "op.task.wait_invalid_token_rejected");
    wait.waitingOn = {"signal:approval:abc"};
    wait.checkpoint = objectOf({{"step", Json(1)}});
    check(runOps(3, {Op{wait}}), "op.task.wait_ok");
    check(state.tasks.at("t-1-0").status == "waiting" &&
              state.tasks.at("t-1-0").waitingOn.size() == 1,
          "op.task.wait_record");
    auto requeue = taskOp("requeue", "t-1-0");
    check(runOps(4, {Op{requeue}}) && state.tasks.at("t-1-0").status == "pending",
          "op.task.requeue_from_waiting");
    check(runOps(5, {Op{taskOp("start", "t-1-0")}}), "op.task.restart_waiting_task");
    check(state.tasks.at("t-1-0").attempt == 2, "op.task.attempt_counts_restarts");
    auto failWaiting = taskOp("fail", "t-1-0");
    failWaiting.error = "aborted";
    failWaiting.errorKind = "aborted";
    check(runOps(6, {Op{failWaiting}}), "op.task.fail_from_waiting");
    check(state.tasks.at("t-1-0").status == "failed" &&
              state.tasks.at("t-1-0").errorKind == "aborted",
          "op.task.fail_record");
    check(!runOps(7, {Op{failWaiting}}), "op.task.fail_twice_rejected");

    // new task for sleep/requeue/completing
    TaskOp create2 = taskCreate("t-7-0");
    check(runOps(7, {Op{create2}}), "op.task.create_second");
    check(runOps(8, {Op{taskOp("start", "t-7-0")}}), "op.task.start_second");
    auto sleep = taskOp("sleep", "t-7-0");
    sleep.phase = "later";
    check(!runOps(9, {Op{sleep}}), "op.task.sleep_requires_until");
    sleep.until = 1700000100000LL;
    check(runOps(9, {Op{sleep}}), "op.task.sleep_ok");
    check(state.tasks.at("t-7-0").status == "sleeping" && state.tasks.at("t-7-0").phase == "later",
          "op.task.sleep_record");
    auto upgrade = taskOp("upgrade", "t-7-0");
    upgrade.version = "2.0.0";
    upgrade.checkpoint = objectOf({{"v", Json(2)}});
    check(runOps(10, {Op{upgrade}}), "op.task.upgrade_ok");
    check(
        state.tasks.at("t-7-0").version == "2.0.0" && state.tasks.at("t-7-0").status == "sleeping",
        "op.task.upgrade_record");
    upgrade.version = "bad";
    check(!runOps(11, {Op{upgrade}}), "op.task.upgrade_bad_semver");
    auto failSleep = taskOp("fail", "t-7-0");
    failSleep.error = "stop";
    check(runOps(11, {Op{failSleep}}), "op.task.fail_sleeping");

    // completing/done with owned child
    TaskOp create3 = taskCreate("t-12-0");
    check(runOps(12, {Op{create3}}), "op.task.create_parent");
    check(runOps(13, {Op{taskOp("start", "t-12-0")}}), "op.task.start_parent");
    TaskOp child = taskCreate("t-13-0");
    child.owner = "t-12-0";
    check(runOps(13, {Op{child}}), "op.task.create_child_same_commit");
    check(runOps(14, {Op{taskOp("start", "t-13-0")}}), "op.task.start_child");
    // parent completing while child running: allowed to completing
    TaskOp completing = taskOp("completing", "t-12-0");
    completing.result = objectOf({{"partial", Json(true)}});
    check(runOps(15, {Op{completing}}), "op.task.completing_ok");
    check(state.tasks.at("t-12-0").status == "completing", "op.task.completing_record");
    auto done = taskOp("done", "t-12-0");
    check(!runOps(16, {Op{done}}), "op.task.done_blocked_by_live_child");
    TaskOp childDone = taskOp("done", "t-13-0");
    check(runOps(16, {Op{childDone}}), "op.task.child_done");
    check(runOps(17, {Op{done}}), "op.task.done_after_child_terminal");
    check(state.tasks.at("t-12-0").status == "done", "op.task.done_record");
    check(!runOps(18, {Op{taskOp("fail", "t-12-0")}}), "op.task.fail_done_rejected");

    // duplicates and ids
    TaskOp wrongId = taskCreate("t-18-5");
    auto failed = validateOps(state, 18, {Op{wrongId}});
    check(!failed.has_value() && failed.error().code == "invalid_task_op",
          "op.task.create_wrong_id");
    TaskOp good = taskCreate("t-18-0");
    check(validateOps(state, 18, {Op{good}}).has_value(), "op.task.create_validate_ok");
    SessionState copy = state;
    check(applyCommit(&copy, 18, {Op{good}}).has_value(), "op.task.apply_ok");
    auto dupTask = applyCommit(&copy, 19, {Op{taskCreate("t-19-0")}});
    check(dupTask.has_value(), "op.task.second_create_ok");
}

static void testEffectSignalRecipe() {
    SessionState state;
    EffectOp intent;
    intent.phase = "intent";
    intent.key = "t-1-0:run:0";
    intent.cls = "atMostOnce";
    intent.kind = "process.exec";
    intent.hasArgs = true;
    intent.args = objectOf({{"command", Json("true")}});
    check(applyCommit(&state, 1, {Op{intent}}).has_value(), "op.effect.intent_ok");
    check(state.effects.at("t-1-0:run:0").hasIntent, "op.effect.intent_recorded");
    check(!applyCommit(&state, 2, {Op{intent}}).has_value(), "op.effect.duplicate_intent_rejected");
    EffectOp result;
    result.phase = "result";
    result.key = "t-1-0:run:0";
    result.ok = true;
    result.hasValue = true;
    result.value = objectOf({{"exitCode", Json(0)}});
    check(applyCommit(&state, 2, {Op{result}}).has_value(), "op.effect.result_ok");
    const auto recordedResult = state.effects.at("t-1-0:run:0").result;
    check(recordedResult && recordedResult->ok, "op.effect.result_recorded");
    check(!applyCommit(&state, 3, {Op{result}}).has_value(), "op.effect.duplicate_result_rejected");
    EffectOp failResult;
    failResult.phase = "result";
    failResult.key = "t-1-0:run:1";
    failResult.ok = false;
    failResult.error = "boom";
    failResult.uncertain = true;
    check(applyCommit(&state, 3, {Op{failResult}}).has_value(),
          "op.effect.result_without_intent_allowed");
    const auto uncertainResult = state.effects.at("t-1-0:run:1").result;
    check(uncertainResult && uncertainResult->uncertain, "op.effect.uncertain_recorded");
    EffectOp parseBad = failResult;
    parseBad.error.clear();
    auto badJson = opToJson(Op{parseBad});
    // opToJson omits error when unsuccessful? construct raw JSON to test parser
    auto parsedBad = parseOp(objectOf({{"op", Json("effect")},
                                       {"phase", Json("result")},
                                       {"key", Json("k")},
                                       {"ok", Json(false)}}));
    check(!parsedBad.has_value(), "op.effect.failed_result_requires_error");
    auto parsedBadClass = parseOp(objectOf({{"op", Json("effect")},
                                            {"phase", Json("intent")},
                                            {"key", Json("k")},
                                            {"class", Json("weird")},
                                            {"kind", Json("x")},
                                            {"args", Json::object()}}));
    check(!parsedBadClass.has_value(), "op.effect.bad_class_rejected");

    SignalOp sig;
    sig.key = "approval:abc";
    sig.name = "approval";
    sig.version = 1;
    sig.value = objectOf({{"decision", Json("allow")}});
    check(applyCommit(&state, 4, {Op{sig}}).has_value(), "op.signal.write");
    sig.value = objectOf({{"decision", Json("deny")}});
    check(applyCommit(&state, 5, {Op{sig}}).has_value(), "op.signal.overwrite");
    check(state.signals.at("approval:abc").value.find("decision")->asString() == "deny",
          "op.signal.latest_wins");
    auto badSig = parseOp(objectOf({{"op", Json("signal")},
                                    {"key", Json("k")},
                                    {"name", Json("n")},
                                    {"version", Json(0)},
                                    {"value", Json::object()}}));
    check(!badSig.has_value(), "op.signal.bad_version_rejected");

    RecipeOp recipe = validRecipe();
    // contextHead requires existing entry
    recipe.contextHead = "e-1-0";
    auto missingHead = parseOp(objectOf({{"op", Json("recipe")},
                                         {"v", Json(1)},
                                         {"model", Json("m")},
                                         {"provider", Json("p")},
                                         {"wire", Json("w")},
                                         {"effort", Json("low")},
                                         {"sections", Json::array()},
                                         {"tools", Json::array()},
                                         {"toolDeltas", Json::array()},
                                         {"cacheBreakpoints", Json::array()},
                                         {"contextHead", Json("e-9-9")},
                                         {"registrySnapshot", Json::array()},
                                         {"bodyHash", Json("0011223344556677")},
                                         {"url", Json("https://x")},
                                         {"headers", Json::array()}}));
    check(missingHead.has_value(), "op.recipe.parse_ok");
    if (missingHead) {
        SessionState withEntry;
        check(applyCommit(&withEntry, 1, {makeEntry()}).has_value(), "op.recipe.setup_entry");
        auto badHead = applyCommit(&withEntry, 2, {*missingHead});
        check(!badHead.has_value() && badHead.error().code == "invalid_op",
              "op.recipe.context_head_missing_rejected");
    }
    SessionState recipeState;
    check(applyCommit(&recipeState, 1, {makeEntry()}).has_value(), "op.recipe.setup_entry2");
    auto recipeInfo = applyCommit(&recipeState, 2, {Op{recipe}});
    check(recipeInfo.has_value() && recipeInfo->recipeId == "r-2-0" &&
              recipeState.recipes.contains("r-2-0"),
          "op.recipe.apply_derived_id");
    RecipeOp badHash = validRecipe();
    badHash.bodyHash = "xyz";
    check(!parseOp(opToJson(Op{badHash})).has_value(), "op.recipe.bad_body_hash_rejected");
    RecipeOp badEffort = validRecipe();
    badEffort.effort = "turbo";
    check(!parseOp(opToJson(Op{badEffort})).has_value(), "op.recipe.bad_effort_rejected");
    RecipeOp badRegistry = validRecipe();
    badRegistry.registrySnapshot = arrayOf(
        {objectOf({{"name", Json("x")}, {"version", Json("1.0.0")}, {"hash", Json("abc")}})});
    check(!parseOp(opToJson(Op{badRegistry})).has_value(), "op.recipe.bad_registry_hash_rejected");
    RecipeOp badSection = validRecipe();
    badSection.sections = arrayOf({objectOf({{"name", Json("p")}, {"hash", Json("nothex")}})});
    check(!parseOp(opToJson(Op{badSection})).has_value(), "op.recipe.bad_section_hash_rejected");
}

static void testCommitBuilderAtomicityAndConcurrency() {
    const std::string dir = writeSession("commit");
    auto writer = LogWriter::open(dir);
    check(writer.has_value(), "op.builder.writer_open");
    int clockCalls = 0;
    CommitBuilder builder(**writer, SessionState{}, [&clockCalls] {
        return 1700000000000LL + static_cast<std::int64_t>(clockCalls++);
    });

    auto badDoc = DocOp{"meta", 2, Json::object()};
    auto failed = builder.commit({Op{badDoc}});
    check(!failed.has_value() && failed.error().code == "doc_version_unsupported",
          "op.builder.validation_fails_before_write");
    auto info = builder.commit({makeEntry("valid")});
    check(info.has_value() && info->seq == 1, "op.builder.next_seq_not_consumed");
    auto bad = builder.commit({makeEntry(), Op{badDoc}});
    check(!bad.has_value(), "op.builder.partial_batch_rejected");
    check(builder.state().entries.size() == 1 && builder.state().seq == 1,
          "op.builder.state_unchanged_on_fail");

    constexpr int kThreads = 6;
    constexpr int kPerThread = 10;
    std::atomic<int> okCount{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&builder, &okCount] {
            for (int i = 0; i < 10; ++i) {
                auto result = builder.commit({makeEntry("concurrent")});
                if (result.has_value()) okCount.fetch_add(1);
            }
        });
    }
    for (auto &thread : threads) thread.join();
    check(okCount.load() == kThreads * kPerThread, "op.builder.concurrent_all_committed");
    check(builder.state().seq == 1 + static_cast<std::uint64_t>(kThreads * kPerThread),
          "op.builder.concurrent_seq_contiguous");
    (**writer).close();

    auto reader = LogReader::openReadOnly(dir);
    check(reader.has_value(), "op.builder.reader_open");
    if (reader) {
        bool seqOk =
            reader->commits().size() == 1 + static_cast<std::size_t>(kThreads * kPerThread);
        for (std::size_t i = 0; i < reader->commits().size() && seqOk; ++i) {
            if (reader->commits()[i].seq != i + 1) seqOk = false;
            auto parsed = parseOps(reader->commits()[i].ops);
            if (!parsed) seqOk = false;
        }
        check(seqOk, "op.builder.log_lines_parse_and_seq_contiguous");
        check(reader->commits().front().ts == 1700000000000LL, "op.builder.clock_injected");
    }
}

int main() {
    testEntryAndDoc();
    testTaskTransitions();
    testEffectSignalRecipe();
    testCommitBuilderAtomicityAndConcurrency();
    return g_fail == 0 ? 0 : 1;
}
