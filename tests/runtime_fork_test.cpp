#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/state/fold.h"
#include "thinking/host.h"
#include "thinking/session.h"
#include "thinking/version.h"

using thinking::CommandEnvelope;
using thinking::forkSession;
using thinking::Host;
using thinking::HostOptions;
using thinking::SessionStore;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::TaskOp;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::unique_ptr<Host> makeHost(const std::string &root) {
    std::filesystem::create_directories(root);
    const std::string manifest = root + "/empty-manifest.json";
    const auto written = thinking::kernel::writeAtomicFile(manifest, "[]");
    check(written.has_value(), "fork.setup.empty_manifest");
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifest;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "fork.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static Json userBody(const std::string &text) {
    return objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
}

static Json metaOf(const std::string &root, const std::string &sessionId) {
    auto ro = SessionStore(root).openReadOnly(sessionId);
    if (!ro) return Json(nullptr);
    const auto it = ro->state().docs.find("meta");
    return it == ro->state().docs.end() ? Json(nullptr) : it->second.value;
}

static std::string createSession(Host &host, const std::string &cwd, const std::string &title,
                                 const std::string &approvalMode = "auto") {
    auto result = host.submit(CommandEnvelope{1, "createSession",
                                              objectOf({{"cwd", Json(cwd)},
                                                        {"title", Json(title)},
                                                        {"model", Json("mock-model")},
                                                        {"provider", Json("mock")},
                                                        {"approvalMode", Json(approvalMode)}})});
    if (!result) {
        check(false, "fork.create_session");
        return "";
    }
    return result->find("sessionId")->asString();
}

static void appendUserEntries(const std::string &root, const std::string &sessionId,
                              const std::vector<std::string> &texts) {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) {
        check(false, "fork.open_writable_append");
        return;
    }
    std::vector<Op> ops;
    for (const auto &text : texts) {
        EntryOp entry;
        entry.kind = "user";
        entry.body = userBody(text);
        ops.emplace_back(entry);
    }
    auto committed = session->commit(std::move(ops));
    check(committed.has_value(), "fork.append_entries_commit");
}

static bool entriesContainText(const Json &viewJson, const std::string &text) {
    const Json *entries = viewJson.find("entries");
    if (entries == nullptr || !entries->isArray()) return false;
    return std::ranges::any_of(entries->asArray(), [&text](const Json &entry) {
        const Json *body = entry.find("body");
        return body != nullptr && thinking::kernel::canonical(*body).contains(text);
    });
}

static std::vector<std::string> entryIds(const Json &viewJson) {
    std::vector<std::string> ids;
    const Json *entries = viewJson.find("entries");
    if (entries == nullptr || !entries->isArray()) return ids;
    for (const auto &entry : entries->asArray()) {
        const Json *id = entry.find("id");
        if (id != nullptr && id->isString()) ids.push_back(id->asString());
    }
    return ids;
}

static std::string entryTextById(const std::string &root, const std::string &sessionId,
                                 const std::string &id) {
    auto ro = SessionStore(root).openReadOnly(sessionId);
    if (!ro) return "";
    const auto it = ro->state().entries.find(id);
    if (it == ro->state().entries.end()) return "";
    return thinking::kernel::canonical(it->second.body);
}

static void testForkAndViewParentChain(const std::string &root, const std::string &work) {
    auto host = makeHost(root);
    if (!host) return;
    const std::string parentId = createSession(*host, work, "Parent Session", "ask");
    check(!parentId.empty(), "fork.parent_created");
    appendUserEntries(root, parentId, {"parent-1", "parent-2", "parent-3"});
    {
        auto ro = SessionStore(root).openReadOnly(parentId);
        check(ro.has_value() && ro->state().head == std::optional<std::string>("e-3-2"),
              "fork.parent_head");
    }
    // fork at explicit entry e-3-1 (prefix parent-1, parent-2).
    auto forked = host->submit(CommandEnvelope{
        2, "fork", objectOf({{"session", Json(parentId)}, {"atEntryId", Json("e-3-1")}})});
    check(forked.has_value() && forked->find("sessionId") != nullptr, "fork.command_ok");
    const std::string childId = forked ? forked->find("sessionId")->asString() : "";
    check(!childId.empty() && childId != parentId, "fork.new_session_id");
    {
        auto ro = SessionStore(root).openReadOnly(childId);
        check(ro.has_value(), "fork.child_readable");
        if (ro) {
            const auto &state = ro->state();
            check(state.entries.empty() && state.tasks.empty() && state.recipes.empty(),
                  "fork.child_no_copied_entries_tasks");
            check(state.seq == 1 && state.docs.size() == 1 && state.docs.contains("meta"),
                  "fork.child_only_meta_doc");
            const Json meta = metaOf(root, childId);
            check(meta.isObject() && meta.find("sessionId")->asString() == childId &&
                      meta.find("parent")->asString() == parentId &&
                      meta.find("forkedFrom")->asString() == "e-3-1" &&
                      meta.find("title")->asString() == "Parent Session" &&
                      meta.find("cwd")->asString() == work &&
                      meta.find("accessMode")->asString() == "full" &&
                      meta.find("approvalMode")->asString() == "ask",
                  "fork.child_meta_copied_and_linked");
            check(state.head == std::nullopt, "fork.child_no_own_entries_head");
        }
    }
    // fork at head.
    auto forkedHead =
        host->submit(CommandEnvelope{3, "fork", objectOf({{"session", Json(parentId)}})});
    check(forkedHead.has_value(), "fork.head_command_ok");
    const std::string childHeadId = forkedHead ? forkedHead->find("sessionId")->asString() : "";
    check(childHeadId != childId && !childHeadId.empty(), "fork.head_new_id");
    check(metaOf(root, childHeadId).find("forkedFrom")->asString() == "e-3-2",
          "fork.head_forked_from_parent_head");

    // 子会话追加条目（含 id 碰撞：child seq3 -> e-3-0 与父前缀 e-3-0 冲突）。
    appendUserEntries(root, childId, {"child-1", "child-2"});
    appendUserEntries(root, childId, {"child-3"});
    auto childOpen =
        host->submit(CommandEnvelope{4, "openView", objectOf({{"session", Json(childId)}})});
    check(childOpen.has_value(), "fork.child_open_view");
    if (childOpen) {
        const auto ids = entryIds(*childOpen);
        check(ids.size() == 5, "fork.child_effective_entry_count");
        check(ids[0] == "e-3-0" && ids[1] == "e-3-1" && ids[2] == "e-2-0" && ids[3] == "e-2-1" &&
                  ids[4] != "e-3-0" && ids[4].starts_with("e-3-0@"),
              "fork.child_prefix_ids_preserved_and_collision_remapped");
        std::set<std::string> unique(ids.begin(), ids.end());
        check(unique.size() == ids.size(), "fork.child_entry_ids_unique");
        check(entriesContainText(*childOpen, "parent-1") &&
                  entriesContainText(*childOpen, "parent-2") &&
                  entriesContainText(*childOpen, "child-1") &&
                  entriesContainText(*childOpen, "child-2") &&
                  entriesContainText(*childOpen, "child-3") &&
                  !entriesContainText(*childOpen, "parent-3"),
              "fork.child_prefix_and_own_entries");
        const Json *metaDoc = childOpen->find("docs")->find("meta");
        check(metaDoc != nullptr && metaDoc->isObject() &&
                  childOpen->find("docs")->find("agent") == nullptr,
              "fork.child_view_docs_only_own");
        // 前缀 entry 与父会话逐字段一致（除父链合并自身影响的头/父子不涉及）。
        for (const auto &entry : childOpen->find("entries")->asArray()) {
            const Json *id = entry.find("id");
            if (id == nullptr || !id->isString()) continue;
            if (id->asString() == "e-3-0" || id->asString() == "e-3-1") {
                check(thinking::kernel::canonical(
                          entry.find("body")->isObject() ? *entry.find("body") : Json::object()) ==
                          entryTextById(root, parentId, id->asString()),
                      "fork.child_prefix_body_matches_parent");
            }
        }
    }
    // 父会话自身未被修改。
    {
        auto parentView =
            host->submit(CommandEnvelope{5, "openView", objectOf({{"session", Json(parentId)}})});
        check(parentView.has_value() && entryIds(*parentView).size() == 3 &&
                  entryIds(*parentView)[0] == "e-3-0" && entryIds(*parentView)[2] == "e-3-2",
              "fork.parent_view_unchanged");
    }
    // 跨父链合并窗口：max=2 得到最后两条（child-2, child-3），before 指向 child-1；loadEarlier 补齐到父前缀。
    auto windowed = host->submit(
        CommandEnvelope{6, "openView",
                        objectOf({{"session", Json(childId)},
                                  {"window", objectOf({{"max", Json(2)}, {"min", Json(1)}})}})});
    check(windowed.has_value() && entryIds(*windowed).size() == 2 &&
              windowed->find("before") != nullptr &&
              windowed->find("before")->asString() == "e-2-0",
          "fork.child_window_across_parent_chain");
    if (windowed) {
        const std::string viewId = windowed->find("viewId")->asString();
        auto earlier = host->submit(
            CommandEnvelope{7, "loadEarlier",
                            objectOf({{"view", Json(viewId)},
                                      {"before", Json(windowed->find("before")->asString())},
                                      {"count", Json(50)}})});
        check(earlier.has_value(), "fork.child_load_earlier_ok");
        if (earlier) {
            const auto items = earlier->find("items")->asArray();
            check(items.size() == 3 && items[0].find("id")->asString() == "e-3-0" &&
                      items[1].find("id")->asString() == "e-3-1" &&
                      items[2].find("id")->asString() == "e-2-0" &&
                      earlier->find("before")->isNull(),
                  "fork.child_load_earlier_reaches_parent_prefix");
        }
    }
    // 导出 fork 展开前缀（不含父第 3 条）。
    auto exported = host->submit(CommandEnvelope{
        8, "export", objectOf({{"session", Json(childId)}, {"format", Json("markdown")}})});
    check(exported.has_value(), "fork.child_export_ok");
    if (exported) {
        const std::string content = exported->find("content")->asString();
        check(content.contains("parent-1") && content.contains("parent-2") &&
                  content.contains("child-3") && !content.contains("parent-3"),
              "fork.child_export_expands_prefix");
    }
    // 父删除：打开/导出该 fork 返回 parent_missing；child 自身日志仍可读。
    {
        auto childRo = SessionStore(root).openReadOnly(childId);
        check(childRo.has_value(), "fork.child_own_log_still_readable");
    }
    std::filesystem::remove_all(std::filesystem::path(root) / parentId);
    auto missingView =
        host->submit(CommandEnvelope{9, "openView", objectOf({{"session", Json(childId)}})});
    check(!missingView.has_value() && missingView.error().code == "parent_missing",
          "fork.parent_deleted_open_view_parent_missing");
    auto missingExport = host->submit(CommandEnvelope{
        10, "export", objectOf({{"session", Json(childId)}, {"format", Json("jsonl")}})});
    check(!missingExport.has_value() && missingExport.error().code == "parent_missing",
          "fork.parent_deleted_export_parent_missing");
    auto missingFork =
        host->submit(CommandEnvelope{11, "fork", objectOf({{"session", Json(childId)}})});
    check(!missingFork.has_value() && missingFork.error().code == "parent_missing",
          "fork.parent_deleted_fork_parent_missing");
    check(host->shutdown().has_value(), "fork.shutdown");
}

static void testDepthLimit(const std::string &rootDepth, const std::string &work) {
    auto host = makeHost(rootDepth);
    if (!host) return;
    const std::string rootId = createSession(*host, work, "Depth Root");
    std::string current = rootId;
    SessionStore store(rootDepth);
    for (int level = 1; level <= 16; ++level) {
        auto forked = forkSession(store, current, std::nullopt, 1700000000000LL + level);
        check(forked.has_value(), "fork.depth_allowed");
        if (!forked) break;
        current = *forked;
    }
    auto tooDeep = forkSession(store, current, std::nullopt, 1700000002000LL);
    check(!tooDeep.has_value() && tooDeep.error().code == "parent_chain_too_deep",
          "fork.depth_exceeds_16_rejected");
    // 深度 16 的会话 openView 仍可沿父链合并。
    auto view =
        host->submit(CommandEnvelope{20, "openView", objectOf({{"session", Json(current)}})});
    check(view.has_value(), "fork.depth_max_view_ok");
    check(host->shutdown().has_value(), "fork.depth_shutdown");
}

static void testArchiveAndList(const std::string &rootArchive, const std::string &work) {
    auto host = makeHost(rootArchive);
    if (!host) return;
    const std::string parentId = createSession(*host, work, "Archive Parent");
    auto forked = host->submit(CommandEnvelope{2, "fork", objectOf({{"session", Json(parentId)}})});
    check(forked.has_value(), "fork.archive_fork_ok");
    const std::string childId = forked ? forked->find("sessionId")->asString() : "";
    // 子会话放一个待调度任务（generation pending）。
    {
        SessionStore store(rootArchive);
        auto child = store.openWritable(childId);
        check(child.has_value(), "fork.archive_child_open");
        if (child) {
            const std::uint64_t seq = child->state().seq + 1;
            TaskOp create;
            create.type = "create";
            create.id = "t-" + std::to_string(seq) + "-0";
            create.name = "generation";
            create.version = "1.0.0";
            create.phase = "prepare";
            check(child->commit({Op{create}}).has_value(), "fork.archive_child_task_created");
        }
    }
    // rename。
    auto renamed = host->submit(CommandEnvelope{
        3, "rename", objectOf({{"session", Json(parentId)}, {"title", Json("Renamed Parent")}})});
    check(renamed.has_value() &&
              metaOf(rootArchive, parentId).find("title")->asString() == "Renamed Parent",
          "fork.rename_updates_title");
    // 归档父会话：meta.archived=true、子会话任务被中止、列表默认过滤。
    auto archived =
        host->submit(CommandEnvelope{4, "archive", objectOf({{"session", Json(parentId)}})});
    check(archived.has_value() && archived->find("ok")->asBool(), "fork.archive_command_ok");
    check(metaOf(rootArchive, parentId).find("archived") != nullptr &&
              metaOf(rootArchive, parentId).find("archived")->isBool() &&
              metaOf(rootArchive, parentId).find("archived")->asBool(),
          "fork.archive_meta_flag");
    {
        SessionStore store(rootArchive);
        auto child = store.openReadOnly(childId);
        bool childTaskAborted = false;
        if (child) {
            for (const auto &[id, task] : child->state().tasks) {
                (void)id;
                if (task.status == "failed" && task.errorKind == "aborted") {
                    childTaskAborted = true;
                }
            }
        }
        check(childTaskAborted, "fork.archive_aborts_child_tasks");
    }
    auto listed = host->submit(CommandEnvelope{5, "listSessions", Json::object()});
    bool parentListed = false;
    bool childListed = false;
    if (listed && listed->find("sessions") != nullptr) {
        for (const auto &item : listed->find("sessions")->asArray()) {
            const Json *id = item.find("sessionId");
            if (id != nullptr && id->isString()) {
                if (id->asString() == parentId) parentListed = true;
                if (id->asString() == childId) childListed = true;
            }
        }
    }
    check(listed.has_value() && !parentListed && childListed, "fork.list_hides_archived_session");
    auto listedAll = host->submit(
        CommandEnvelope{6, "listSessions", objectOf({{"includeArchived", Json(true)}})});
    bool parentListedAll = false;
    bool archivedFlag = false;
    if (listedAll && listedAll->find("sessions") != nullptr) {
        for (const auto &item : listedAll->find("sessions")->asArray()) {
            const Json *id = item.find("sessionId");
            if (id != nullptr && id->isString() && id->asString() == parentId) {
                parentListedAll = true;
                archivedFlag = item.find("archived") != nullptr &&
                               item.find("archived")->isBool() && item.find("archived")->asBool();
            }
        }
    }
    check(parentListedAll && archivedFlag, "fork.list_include_archived_flag");
    // 归档会话不调度：归档后添加 pending task，等待应保持 pending。
    {
        SessionStore store(rootArchive);
        auto parent = store.openWritable(parentId);
        if (parent) {
            const std::uint64_t seq = parent->state().seq + 1;
            TaskOp create;
            create.type = "create";
            create.id = "t-" + std::to_string(seq) + "-0";
            create.name = "generation";
            create.version = "1.0.0";
            create.phase = "prepare";
            check(parent->commit({Op{create}}).has_value(), "fork.archive_pending_task_added");
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(180));
    {
        auto ro = SessionStore(rootArchive).openReadOnly(parentId);
        bool stillPending = false;
        if (ro) {
            for (const auto &[id, task] : ro->state().tasks) {
                (void)id;
                if (task.name == "generation" && task.status == "pending" && task.attempt == 0) {
                    stillPending = true;
                }
            }
        }
        check(stillPending, "fork.archive_session_not_scheduled");
    }
    check(host->shutdown().has_value(), "fork.archive_shutdown");
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-fork-test";
    std::filesystem::remove_all(base);
    const std::string work = base.string() + "/work";
    std::filesystem::create_directories(work);
    testForkAndViewParentChain(base.string() + "/root1", work);
    testDepthLimit(base.string() + "/root2", work);
    testArchiveAndList(base.string() + "/root3", work);
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
