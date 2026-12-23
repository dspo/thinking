#include <algorithm>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/recipe/projection.h"
#include "kernel/recipe/recipe.h"
#include "kernel/state/apply.h"

using thinking::kernel::activeTranscript;
using thinking::kernel::arrayOf;
using thinking::kernel::collectToolDeltas;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::parseOp;
using thinking::kernel::RecipeOp;
using thinking::kernel::SessionState;
using thinking::kernel::validateRecipeOp;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static Json messageBody(const std::string &role, const Json &content) {
    return objectOf({{"message", objectOf({{"role", Json(role)}, {"content", content}})}});
}

static std::string addUser(SessionState &state, const std::string &text,
                           const std::optional<std::string> &parent = std::nullopt) {
    EntryOp op;
    op.kind = "user";
    op.body = messageBody("user", Json(text));
    op.parent = parent;
    auto applied = thinking::kernel::applyCommit(&state, state.seq + 1, {Op{op}});
    check(applied.has_value(), "projection.setup.user");
    return applied ? applied->entryIds[0] : "";
}

static std::string addEntry(SessionState &state, const std::string &kind, Json body,
                            const std::optional<std::string> &parent = std::nullopt) {
    EntryOp op;
    op.kind = kind;
    op.body = std::move(body);
    op.parent = parent;
    auto applied = thinking::kernel::applyCommit(&state, state.seq + 1, {Op{op}});
    check(applied.has_value(), "projection.setup.entry");
    return applied ? applied->entryIds[0] : "";
}

static void testBranchAndReset() {
    SessionState state;
    const std::string a = addUser(state, "a");
    const std::string b = addUser(state, "b", a);
    const std::string c = addUser(state, "c", a);
    check(state.head == c, "projection.branch.head_c");
    auto projection = activeTranscript(state);
    check(projection.has_value() && projection->entries.size() == 2 &&
              projection->entries[0].entryId == a && projection->entries[1].entryId == c,
          "projection.branch.only_active_chain");
    auto fromB = activeTranscript(state, b);
    check(fromB.has_value() && fromB->entries.size() == 2 && fromB->entries[0].entryId == a &&
              fromB->entries[1].entryId == b,
          "projection.branch.explicit_head");
    check(!activeTranscript(state, "e-99-0").has_value(), "projection.branch.missing_head");

    SessionState resetState;
    const std::string oldEntry = addUser(resetState, "old");
    const std::string reset = addEntry(resetState, "reset", objectOf({{"reason", Json("clear")}}));
    const std::string after = addUser(resetState, "after");
    auto resetProjection = activeTranscript(resetState);
    check(resetProjection.has_value() && resetProjection->entries.size() == 1 &&
              resetProjection->entries[0].entryId == after,
          "projection.reset.stops_at_reset_exclusive");
    auto atReset = activeTranscript(resetState, reset);
    check(atReset.has_value() && atReset->entries.empty(), "projection.reset.head_is_reset_empty");
    (void)oldEntry;
}

static void testCompaction() {
    SessionState state;
    const std::string a = addUser(state, "old-a");
    const std::string b = addUser(state, "keep-b");
    const std::string c = addUser(state, "keep-c");
    const std::string compaction = addEntry(
        state, "compaction", objectOf({{"summary", Json("summary text")}, {"head", Json(b)}}));
    const std::string d = addUser(state, "after-d");
    check(state.head == d, "projection.compaction.head_after");
    auto projection = activeTranscript(state);
    check(projection.has_value(), "projection.compaction.ok");
    if (!projection) return;
    check(projection->compaction.has_value() && projection->compaction->entryId == compaction &&
              projection->compaction->summary == "summary text" &&
              projection->compaction->headEntryId == b,
          "projection.compaction.metadata");
    check(projection->entries.size() == 4, "projection.compaction.entry_count");
    if (projection->entries.size() == 4) {
        check(projection->entries[0].synthetic && projection->entries[0].kind == "system" &&
                  projection->entries[0].body.find("text")->asString() == "summary text" &&
                  projection->entries[0].entryId == compaction + "#summary",
              "projection.compaction.synthetic_summary_first");
        check(projection->entries[1].entryId == b && projection->entries[2].entryId == c &&
                  projection->entries[3].entryId == d,
              "projection.compaction.retains_from_head");
    }
    check(std::ranges::none_of(projection->entries,
                               [&](const auto &entry) { return entry.entryId == a; }),
          "projection.compaction.drops_before_head");

    // Compaction head must be on the active chain.
    SessionState bad;
    addUser(bad, "x");
    addEntry(bad, "compaction", objectOf({{"summary", Json("s")}, {"head", Json("e-99-0")}}));
    auto badProjection = activeTranscript(bad);
    check(!badProjection.has_value() && badProjection.error().code == "invalid_compaction",
          "projection.compaction.missing_head_rejected");
}

static void testContextEdits() {
    SessionState state;
    const std::string a = addUser(state, "original");
    const std::string edit1 = addEntry(
        state, "context_edit", objectOf({{"target", Json(a)}, {"replacement", Json("replaced")}}));
    auto projection = activeTranscript(state);
    check(projection.has_value() && projection->entries.size() == 1 &&
              projection->entries[0].entryId == a &&
              projection->entries[0].replacementText == std::optional<std::string>("replaced"),
          "projection.edit.replacement");
    check(projection && projection->appliedEdits.size() == 1 &&
              projection->appliedEdits[0].editEntryId == edit1 &&
              projection->appliedEdits[0].target == a && !projection->appliedEdits[0].omitted,
          "projection.edit.applied_record");
    auto again = activeTranscript(state);
    check(again.has_value() && again->entries.size() == 1 &&
              again->entries[0].replacementText == std::optional<std::string>("replaced"),
          "projection.edit.idempotent");

    SessionState edit2State = state;
    addEntry(edit2State, "context_edit",
             objectOf({{"target", Json(a)}, {"replacement", Json("replaced-twice")}}));
    auto twice = activeTranscript(edit2State);
    check(twice.has_value() && twice->entries.size() == 1 &&
              twice->entries[0].replacementText == std::optional<std::string>("replaced-twice") &&
              twice->appliedEdits.size() == 2,
          "projection.edit.multiple_edits_last_wins");

    SessionState omitState;
    const std::string b = addUser(omitState, "to-omit");
    const std::string keep = addUser(omitState, "keep");
    addEntry(omitState, "context_edit", objectOf({{"target", Json(b)}, {"omit", Json(true)}}));
    auto omitted = activeTranscript(omitState);
    check(
        omitted.has_value() && omitted->entries.size() == 1 && omitted->entries[0].entryId == keep,
        "projection.edit.omit_removes_entry");
    check(omitted && omitted->appliedEdits.size() == 1 && omitted->appliedEdits[0].omitted &&
              omitted->appliedEdits[0].target == b,
          "projection.edit.omit_recorded");
    addEntry(omitState, "context_edit",
             objectOf({{"target", Json(b)}, {"replacement", Json("resurrect")}}));
    auto stillOmitted = activeTranscript(omitState);
    check(stillOmitted.has_value() && stillOmitted->entries.size() == 1 &&
              stillOmitted->entries[0].entryId == keep,
          "projection.edit.omit_not_resurrected");
}

static void testCustomUsageAndToolDeltas() {
    SessionState state;
    const std::string u1 = addUser(state, "first");
    addEntry(state, "custom",
             objectOf({{"customType", Json("thinking.reminder")}, {"data", Json(1)}}));
    addEntry(state, "usage",
             objectOf({{"input", Json(1)},
                       {"output", Json(2)},
                       {"cacheRead", Json(0)},
                       {"cacheWrite", Json(0)}}));
    EntryOp assistant;
    assistant.kind = "assistant";
    assistant.body = messageBody(
        "assistant",
        arrayOf({objectOf({{"type", Json("text")}, {"text", Json("hi")}}),
                 objectOf({{"type", Json("tool_addition")},
                           {"tools", arrayOf({objectOf({{"name", Json("Read")}})})}})}));
    auto appliedAssistant = thinking::kernel::applyCommit(&state, state.seq + 1, {Op{assistant}});
    check(appliedAssistant.has_value(), "projection.setup.assistant_delta");
    const std::string a = appliedAssistant ? appliedAssistant->entryIds[0] : "";
    EntryOp userDelta;
    userDelta.kind = "user";
    userDelta.body = messageBody(
        "user",
        arrayOf({objectOf({{"type", Json("tool_removal")}, {"names", arrayOf({Json("Old")})}}),
                 objectOf({{"type", Json("tool_addition")},
                           {"tools", arrayOf({objectOf({{"name", Json("Grep")}})})}})}));
    auto appliedUser = thinking::kernel::applyCommit(&state, state.seq + 1, {Op{userDelta}});
    check(appliedUser.has_value(), "projection.setup.user_delta");
    const std::string u2 = appliedUser ? appliedUser->entryIds[0] : "";

    auto projection = activeTranscript(state);
    check(projection.has_value() && projection->entries.size() == 3,
          "projection.exclude.custom_usage_and_edit_meta");
    if (projection) {
        check(projection->entries[0].entryId == u1 && projection->entries[1].entryId == a &&
                  projection->entries[2].entryId == u2,
              "projection.order_preserved");
        auto deltas = collectToolDeltas(*projection);
        check(deltas.size() == 3, "projection.tool_deltas.count");
        if (deltas.size() == 3) {
            check(deltas[0].entryId == a && deltas[0].blockType == "tool_addition" &&
                      deltas[1].entryId == u2 && deltas[1].blockType == "tool_removal" &&
                      deltas[2].entryId == u2 && deltas[2].blockType == "tool_addition",
                  "projection.tool_deltas.order_and_positions");
            check(deltas[1].block.find("names")->asArray()[0].asString() == "Old",
                  "projection.tool_deltas.payload_preserved");
        }
    }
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
    op.cacheBreakpoints = arrayOf({Json("system-end")});
    op.registrySnapshot = arrayOf({objectOf({{"name", Json("coding")},
                                             {"version", Json("1.0.0")},
                                             {"hash", Json(std::string(64, 'a'))}})});
    op.bodyHash = "0011223344556677";
    op.url = "https://example.invalid/v1/messages";
    op.headers = arrayOf({Json("content-type: application/json")});
    return op;
}

static void testRecipeValidation() {
    RecipeOp valid = validRecipe();
    check(validateRecipeOp(valid).has_value(), "projection.recipe.valid");
    RecipeOp badEffort = valid;
    badEffort.effort = "extreme";
    auto effortResult = validateRecipeOp(badEffort);
    check(!effortResult.has_value() && effortResult.error().code == "invalid_op",
          "projection.recipe.bad_effort");
    RecipeOp badHash = valid;
    badHash.bodyHash = "zz";
    auto hashResult = validateRecipeOp(badHash);
    check(!hashResult.has_value() && hashResult.error().code == "invalid_op",
          "projection.recipe.bad_body_hash");
    RecipeOp badRegistry = valid;
    badRegistry.registrySnapshot = arrayOf(
        {objectOf({{"name", Json("x")}, {"version", Json("1.0.0")}, {"hash", Json("short")}})});
    check(!validateRecipeOp(badRegistry).has_value(), "projection.recipe.bad_registry_hash");
    RecipeOp badSection = valid;
    badSection.sections = arrayOf({objectOf({{"name", Json("p")}, {"hash", Json("nothex")}})});
    check(!validateRecipeOp(badSection).has_value(), "projection.recipe.bad_section_hash");
    RecipeOp badUppercase = valid;
    badUppercase.bodyHash = "001122334455667A";
    check(!validateRecipeOp(badUppercase).has_value(), "projection.recipe.uppercase_hash_rejected");
    auto parsed = parseOp(thinking::kernel::opToJson(Op{valid}));
    check(parsed.has_value() && std::holds_alternative<RecipeOp>(*parsed),
          "projection.recipe.serialize_roundtrip");
}

int main() {
    testBranchAndReset();
    testCompaction();
    testContextEdits();
    testCustomUsageAndToolDeltas();
    testRecipeValidation();
    return g_fail == 0 ? 0 : 1;
}
