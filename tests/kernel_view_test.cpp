#include <algorithm>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/recipe/projection.h"
#include "kernel/state/apply.h"
#include "kernel/view/messages.h"
#include "kernel/view/view.h"

using thinking::kernel::applyCommit;
using thinking::kernel::arrayOf;
using thinking::kernel::canonical;
using thinking::kernel::DocOp;
using thinking::kernel::EntryOp;
using thinking::kernel::entryViewJson;
using thinking::kernel::fillGapToJson;
using thinking::kernel::Json;
using thinking::kernel::LivePatchDelta;
using thinking::kernel::LivePatchMessage;
using thinking::kernel::LivePatchReplace;
using thinking::kernel::livePatchToJson;
using thinking::kernel::loadEarlierToJson;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::openViewToJson;
using thinking::kernel::parseJson;
using thinking::kernel::parseLivePatch;
using thinking::kernel::SessionState;
using thinking::kernel::SignalOp;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;
using thinking::kernel::taskViewJson;
using thinking::kernel::View;
using thinking::kernel::ViewCommitEvent;
using thinking::kernel::viewCommitToJson;
using thinking::kernel::ViewManager;
using thinking::kernel::ViewWindow;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static Json userBody(const std::string &text) {
    return objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
}

static void commitOps(SessionState &state, std::vector<Op> ops, const char *name) {
    check(applyCommit(&state, state.seq + 1, ops).has_value(), name);
}

static std::string addUser(SessionState &state, const std::string &text) {
    EntryOp entry;
    entry.kind = "user";
    entry.body = userBody(text);
    const std::uint64_t seq = state.seq + 1;
    commitOps(state, {Op{entry}}, "view.setup.entry");
    return "e-" + std::to_string(seq) + "-0";
}

static void testWindowRules() {
    SessionState many;
    for (int i = 0; i < 120; ++i) addUser(many, "m" + std::to_string(i));
    ViewManager manager("session-1");
    auto open = manager.openView(many);
    check(open.has_value(), "view.window.open_ok");
    if (open) {
        check(open->viewId == "view-1", "view.window.view_id");
        check(open->cursor == 120, "view.window.cursor");
        check(open->entries.size() == 100, "view.window.default_max_100");
        check(!open->entries.empty() && open->entries.front().id == "e-21-0" &&
                  open->entries.back().id == "e-120-0",
              "view.window.latest_100_entries");
        check(open->before == std::optional<std::string>("e-20-0"),
              "view.window.before_older_entry");
        check(!open->wake.active, "view.window.wake_idle");
    }
    auto json = openViewToJson(*open);
    check(json.find("viewId") && json.find("cursor") && json.find("entries") &&
              json.find("before") && json.find("docs") && json.find("tasks") && json.find("wake"),
          "view.window.open_json_fields");
    check(json.find("entries")->asArray().size() == 100 &&
              json.find("entries")->asArray().front().find("id")->asString() == "e-21-0",
          "view.window.open_json_entries");

    auto small = manager.openView(many, std::nullopt, ViewWindow{10, 5});
    check(small.has_value() && small->entries.size() == 10 &&
              small->before == std::optional<std::string>("e-110-0"),
          "view.window.custom_max_min");
    auto normalized = manager.openView(many, std::nullopt, ViewWindow{5, 10});
    check(normalized.has_value() && normalized->entries.size() == 10, "view.window.min_raises_max");

    SessionState few;
    for (int i = 0; i < 30; ++i) addUser(few, "f" + std::to_string(i));
    auto fewer = manager.openView(few);
    check(fewer.has_value() && fewer->entries.size() == 30 && !fewer->before.has_value(),
          "view.window.all_when_below_max");

    // cursor filter in openView.
    auto atCursor = manager.openView(many, 50);
    check(atCursor.has_value() && atCursor->cursor == 50 && atCursor->entries.size() == 50 &&
              atCursor->entries.back().id == "e-50-0",
          "view.window.cursor_filter");

    auto close = manager.closeView(open->viewId);
    check(close.has_value() && manager.size() == 4, "view.window.close");
    auto missing = manager.loadEarlier("view-1", many, "e-20-0");
    check(!missing.has_value() && missing.error().code == "view_not_found",
          "view.window.closed_view_not_found");
}

static void testLoadEarlierFillGapResume() {
    SessionState state;
    for (int i = 0; i < 30; ++i) addUser(state, "t" + std::to_string(i));
    ViewManager manager("s");
    auto open = manager.openView(state, std::nullopt, ViewWindow{10, 5});
    check(open.has_value(), "view.page.open");
    const std::string viewId = open->viewId;
    check(open->before == std::optional<std::string>("e-20-0"), "view.page.before");

    auto earlier = manager.loadEarlier(viewId, state, open->before.value_or(""), 5);
    check(earlier.has_value() && earlier->items.size() == 5, "view.page.load_earlier_count");
    if (earlier) {
        check(earlier->items.front().id == "e-16-0" && earlier->items.back().id == "e-20-0",
              "view.page.load_earlier_items");
        check(earlier->before == std::optional<std::string>("e-15-0"),
              "view.page.load_earlier_new_before");
    }
    auto jsonEarlier = loadEarlierToJson(*earlier);
    check(jsonEarlier.find("items")->asArray().size() == 5 &&
              jsonEarlier.find("before")->asString() == "e-15-0",
          "view.page.load_earlier_json");
    auto firstPage = manager.loadEarlier(viewId, state, "e-1-0", 10);
    check(firstPage.has_value() && firstPage->items.size() == 1 && !firstPage->before.has_value(),
          "view.page.load_earlier_to_start");
    auto badEarlier = manager.loadEarlier(viewId, state, "e-999-0", 5);
    check(!badEarlier.has_value() && badEarlier.error().code == "invalid_view",
          "view.page.load_earlier_unknown_before");

    // fillGap only missing seq entries.
    auto gap = manager.fillGap(viewId, state, 5, 8);
    check(gap.has_value() && gap->items.size() == 4, "view.page.fill_gap_count");
    if (gap) {
        check(gap->items.front().id == "e-5-0" && gap->items.back().id == "e-8-0",
              "view.page.fill_gap_range");
    }
    auto gapJson = fillGapToJson(*gap);
    check(gapJson.find("items")->asArray().size() == 4, "view.page.fill_gap_json");
    auto badGap = manager.fillGap(viewId, state, 8, 5);
    check(!badGap.has_value() && badGap.error().code == "invalid_gap",
          "view.page.fill_gap_inverted_rejected");
    auto emptyGap = manager.fillGap(viewId, state, 100, 200);
    check(emptyGap.has_value() && emptyGap->items.empty(), "view.page.fill_gap_empty");

    // Resume from old cursor and seen set.
    SessionState live = state;
    const std::string n1 = addUser(live, "new-1");
    (void)n1;
    // Advance view via commitEvent to keep manager current, then resume from old cursor 30.
    auto event1 = manager.commitEvent(viewId, live);
    check(event1.has_value() && event1->entries.size() == 1, "view.page.commit_event_new");
    auto resumed = manager.resume(viewId, live, 30);
    check(resumed.has_value() && resumed->cursor == live.seq &&
              resumed->entries.back().id == "e-31-0",
          "view.page.resume_includes_missing");
    auto seen = std::set<std::string>{};
    for (const auto &entry : open->entries) seen.insert(entry.id);
    seen.insert("e-31-0");
    const std::string n2 = addUser(live, "new-2");
    (void)n2;
    auto event2 = manager.commitEvent(viewId, live);
    check(event2.has_value() && event2->entries.size() == 1 && event2->entries[0].id == "e-32-0",
          "view.page.commit_event_second");
    auto resumedSeen = manager.resume(viewId, live, 31, seen);
    check(resumedSeen.has_value() && resumedSeen->entries.size() == 1 &&
              resumedSeen->entries[0].id == "e-32-0" && resumedSeen->cursor == 32,
          "view.page.resume_only_unseen_gap");
}

static void testCommitDiffAndJson() {
    SessionState state;
    commitOps(state, {Op{DocOp{"meta", 1, objectOf({{"title", Json("t1")}})}}},
              "view.diff.setup_doc");
    addUser(state, "a");
    addUser(state, "b");
    addUser(state, "c");
    {
        TaskOp create;
        const std::uint64_t seq = state.seq + 1;
        create.type = "create";
        create.id = taskId(seq, 0);
        create.name = "generation";
        create.version = "1.0.0";
        create.phase = "run";
        commitOps(state, {Op{create}}, "view.diff.setup_task");
    }
    ViewManager manager("sess");
    auto open = manager.openView(state, std::nullopt, ViewWindow{2, 1});
    check(open.has_value() && open->entries.size() == 2 && open->entries[0].id == "e-3-0" &&
              open->entries[1].id == "e-4-0" && open->before == std::optional<std::string>("e-2-0"),
          "view.diff.open_window");
    check(open && open->docs.contains("meta") &&
              open->docs.at("meta").find("title")->asString() == "t1" && open->tasks.size() == 1 &&
              open->tasks[0].status == "pending",
          "view.diff.open_docs_tasks");
    auto openJson = parseJson(canonical(openViewToJson(*open)));
    check(openJson.has_value() && openJson->find("wake")->find("active")->isBool() &&
              openJson->find("wake")->find("active")->asBool(),
          "view.diff.open_json_roundtrip");

    EntryOp newEntry;
    newEntry.kind = "user";
    newEntry.body = userBody("d");
    DocOp updatedDoc{"meta", 1, objectOf({{"title", Json("t2")}})};
    TaskOp start;
    start.type = "start";
    start.id = open->tasks[0].id;
    commitOps(state, {Op{newEntry}, Op{updatedDoc}, Op{start}}, "view.diff.commit6");
    auto event = manager.commitEvent(open->viewId, state);
    check(event.has_value(), "view.diff.commit_event_ok");
    if (event) {
        check(event->view == open->viewId && event->seq == 6, "view.diff.event_header");
        check(event->entries.size() == 1 && event->entries[0].id == "e-6-0",
              "view.diff.event_new_entry");
        check(event->dropped == std::vector<std::string>({"e-3-0"}), "view.diff.event_dropped");
        check(event->before == std::optional<std::string>("e-3-0"), "view.diff.event_before");
        check(event->docs.size() == 1 && event->docs[0].name == "meta" &&
                  event->docs[0].value.find("title")->asString() == "t2",
              "view.diff.event_doc_change");
        check(event->tasks.size() == 1 && event->tasks[0].status == "running",
              "view.diff.event_task_change");
        auto eventJson = viewCommitToJson(*event);
        check(eventJson.find("type")->asString() == "view.commit" &&
                  eventJson.find("dropped")->asArray()[0].asString() == "e-3-0" &&
                  eventJson.find("entries")->asArray().size() == 1,
              "view.diff.event_json");

        // Client incremental window equals fresh open snapshot.
        std::vector<std::string> clientIds;
        for (const auto &entry : open->entries) clientIds.push_back(entry.id);
        for (const auto &entry : event->entries) clientIds.push_back(entry.id);
        for (const auto &dropped : event->dropped) {
            clientIds.erase(std::remove(clientIds.begin(), clientIds.end(), dropped),
                            clientIds.end());
        }
        auto fresh = manager.openView(state, std::nullopt, ViewWindow{2, 1});
        check(fresh.has_value() && clientIds.size() == fresh->entries.size(),
              "view.diff.client_window_size");
        if (fresh) {
            bool equal = clientIds.size() == fresh->entries.size();
            for (std::size_t i = 0; i < clientIds.size() && equal; ++i) {
                equal = clientIds[i] == fresh->entries[i].id;
            }
            check(equal && event->before == fresh->before, "view.diff.incremental_equals_reopen");
            check(event->docs.size() == 1 &&
                      canonical(event->docs[0].value) == canonical(fresh->docs.at("meta")),
                  "view.diff.doc_equals_reopen");
            const Json eventTaskJson = taskViewJson(event->tasks[0]);
            const Json freshTaskJson = taskViewJson(fresh->tasks[0]);
            check(event->tasks.size() == 1 && canonical(eventTaskJson) == canonical(freshTaskJson),
                  "view.diff.task_equals_reopen");
        }
    }
    auto noChange = manager.commitEvent(open->viewId, state);
    check(noChange.has_value() && noChange->entries.empty() && noChange->docs.empty() &&
              noChange->tasks.empty() && noChange->dropped.empty(),
          "view.diff.no_change_empty_event");
    auto closed = manager.closeView(open->viewId);
    check(closed.has_value(), "view.diff.close_ok");
    auto afterClose = manager.commitEvent(open->viewId, state);
    check(!afterClose.has_value() && afterClose.error().code == "view_not_found",
          "view.diff.commit_after_close_rejected");
}

static void testLivePatchMessages() {
    check(thinking::kernel::isValidLiveTarget("partial:run1.0.text"), "view.live.target_text");
    check(thinking::kernel::isValidLiveTarget("partial:run1.12.thinking"),
          "view.live.target_thinking");
    check(thinking::kernel::isValidLiveTarget("tools.call-1.output"), "view.live.target_tools");
    check(!thinking::kernel::isValidLiveTarget("partial:run1.x.text"),
          "view.live.target_bad_index");
    check(!thinking::kernel::isValidLiveTarget("tools.call-1.input"), "view.live.target_bad_tool");
    check(!thinking::kernel::isValidLiveTarget("other"), "view.live.target_other");

    LivePatchMessage message;
    message.session = "sess-1";
    message.runId = "run-1";
    message.seq = 7;
    message.deltas = {LivePatchDelta{"partial:run-1.0.text", "hel"},
                      LivePatchDelta{"partial:run-1.0.thinking", "think"}};
    message.replace = {LivePatchReplace{"tools.call-1.output", objectOf({{"v", Json(1)}})}};
    auto json = livePatchToJson(message);
    check(json.find("type")->asString() == "live.patch" &&
              json.find("session")->asString() == "sess-1" &&
              json.find("runId")->asString() == "run-1" && json.find("seq")->asInt() == 7 &&
              json.find("deltas")->asArray().size() == 2 &&
              json.find("replace")->asArray().size() == 1,
          "view.live.serialize");
    auto parsed = parseLivePatch(json);
    check(parsed.has_value() && !parsed->deltas.empty() &&
              parsed->deltas[0].target == "partial:run-1.0.text" &&
              parsed->deltas[0].append == "hel" && parsed->replace.size() == 1,
          "view.live.roundtrip");
    check(canonical(livePatchToJson(*parsed)) == canonical(json), "view.live.roundtrip_canonical");

    auto badType = parseLivePatch(Json("x"));
    check(!badType.has_value() && badType.error().code == "invalid_live_patch",
          "view.live.parse_non_object");
    Json base = objectOf({{"type", Json("live.patch")},
                          {"session", Json("s")},
                          {"runId", Json("r")},
                          {"seq", Json(1)},
                          {"deltas", Json::array()}});
    check(parseLivePatch(base).has_value(), "view.live.parse_minimal");
    base.asObject().insert_or_assign(
        "deltas", arrayOf({objectOf({{"target", Json("bad")}, {"append", Json("x")}})}));
    auto badTarget = parseLivePatch(base);
    check(!badTarget.has_value(), "view.live.parse_bad_target");
    base.asObject().insert_or_assign("deltas", Json::array());
    base.asObject().erase("session");
    check(!parseLivePatch(base).has_value(), "view.live.parse_missing_session");
}

int main() {
    testWindowRules();
    testLoadEarlierFillGapResume();
    testCommitDiffAndJson();
    testLivePatchMessages();
    return g_fail == 0 ? 0 : 1;
}
