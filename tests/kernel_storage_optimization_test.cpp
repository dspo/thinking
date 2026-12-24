#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/log/reader.h"
#include "kernel/state/fold.h"
#include "kernel/view/parent_chain.h"
#include "thinking/session.h"

using thinking::kernel::arrayOf;
using thinking::kernel::createSessionDir;
using thinking::kernel::DocCatalog;
using thinking::kernel::DocEncoding;
using thinking::kernel::DocOp;
using thinking::kernel::EffectOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::LogConfig;
using thinking::kernel::LogHeader;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::Session;
using thinking::kernel::SessionStore;
using thinking::kernel::SnapshotConfig;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::filesystem::path tempDir(const std::string &tag) {
    const auto dir = std::filesystem::temp_directory_path() / ("thinking-storage-opt-test-" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

static void seedSession(const std::filesystem::path &dir, const std::string &id) {
    check(createSessionDir(dir.string(), LogHeader{1, id, 1700000000000}).has_value(),
          "storage.seed_session");
}

static std::size_t countBlobs(const std::filesystem::path &dir) {
    std::error_code ec;
    const auto blobs = dir / "blobs";
    if (!std::filesystem::is_directory(blobs, ec)) return 0;
    std::size_t count = 0;
    for (const auto &entry : std::filesystem::directory_iterator(blobs, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec)) ++count;
    }
    return count;
}

static std::size_t lineCount(const std::string &text) {
    return static_cast<std::size_t>(std::ranges::count(text, '\n'));
}

static void testBlobDedupAndEffectRetirement() {
    const auto dir = tempDir("blobs");
    seedSession(dir, "0190f0e0-0000-7000-8000-0000000000a1");
    const std::string shared(5000, 'b');
    std::string task;
    {
        auto session = Session::openWritable(dir.string(), LogConfig{1U << 20U, false},
                                             SnapshotConfig{1000000, 1ULL << 40, 1});
        check(session.has_value(), "storage.blob.open");
        if (!session) return;
        EntryOp first;
        first.kind = "user";
        first.body =
            objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(shared)}})}});
        EntryOp second = first;
        check(session->commit({Op{first}, Op{second}}).has_value(),
              "storage.blob.shared_string_commit");
        check(countBlobs(dir) == 1, "storage.blob.shared_string_dedup");

        task = taskId(session->state().seq + 1, 0);
        TaskOp create;
        create.type = "create";
        create.id = task;
        create.name = "generation";
        create.version = "0.1.0";
        create.phase = "run";
        check(session->commit({Op{create}}).has_value(), "storage.effect.task_create");
        TaskOp start;
        start.type = "start";
        start.id = task;
        check(session->commit({Op{start}}).has_value(), "storage.effect.task_start");
        EffectOp result;
        result.phase = "result";
        result.key = task + ":run:0";
        result.ok = true;
        result.hasValue = true;
        result.value = objectOf({{"content", Json(std::string(6000, 'e'))}});
        check(session->commit({Op{result}}).has_value(), "storage.effect.result_commit");
        check(session->state().effects.contains(result.key),
              "storage.effect.retained_while_active");
        check(countBlobs(dir) == 2, "storage.effect.blob_written");
        check(std::filesystem::exists(dir / "journals" / (task + ".jsonl")),
              "storage.journal.separate_file_written");
        TaskOp done;
        done.type = "done";
        done.id = task;
        check(session->commit({Op{done}}).has_value(), "storage.effect.task_done");
        check(session->state().effects.empty(), "storage.effect.retired_on_terminal");
        check(std::filesystem::exists(dir / "entries.log"), "storage.split.entries_log");
        check(std::filesystem::exists(dir / "tasks.log"), "storage.split.tasks_log");
        check(!std::filesystem::exists(dir / "documents"), "storage.split.no_documents_dir");
    }
    const auto entriesBeforeCompact =
        thinking::kernel::readWholeFile((dir / "entries.log").string());
    {
        auto compacted = Session::openWritable(dir.string(), LogConfig{1U << 20U, false},
                                               SnapshotConfig{1, 1ULL << 40, 1});
        check(compacted.has_value(), "storage.compact.reopen");
        if (compacted) {
            check(compacted->state().seq == 5 && compacted->state().effects.empty(),
                  "storage.compact.effects_retired_state");
            check(compacted->state().entries.size() == 2, "storage.compact.entries_preserved");
            const auto entry = compacted->state().entries.begin()->second;
            const Json *message = entry.body.find("message");
            const Json *content = message != nullptr ? message->find("content") : nullptr;
            check(content != nullptr && content->isString() && content->asString() == shared,
                  "storage.blob.resolves_large_string");
        }
    }
    check(countBlobs(dir) == 1, "storage.compact.gc_retired_effect_blob");
    const auto entryLog = dir / "entries.log";
    check(std::filesystem::exists(entryLog), "storage.split.entries_log_after_cp");
    const auto entryLogRaw = thinking::kernel::readWholeFile(entryLog.string());
    check(entryLogRaw.has_value() && lineCount(*entryLogRaw) == 2 &&
              entriesBeforeCompact.has_value() && *entryLogRaw == *entriesBeforeCompact,
          "storage.split.entries_log_not_rewritten");
    check(!std::filesystem::exists(dir / "tasks.json"), "storage.split.no_tasks_json");
    check(!std::filesystem::exists(dir / "docs" / "history"), "storage.split.no_history_dir");
    check(!std::filesystem::exists(dir / "docs" / "latest"), "storage.split.no_latest_dir");
    check(!std::filesystem::exists(dir / "journals" / (task + ".jsonl")),
          "storage.journal.retired_at_checkpoint");
    check(!std::filesystem::exists(dir / "log-000001.seg"), "storage.split.no_legacy_segment");
    const auto snapRaw = thinking::kernel::readWholeFile((dir / "snap-5.snap").string());
    std::optional<Json> snapParsed;
    if (snapRaw) {
        auto parsed = thinking::kernel::parseJson(*snapRaw);
        if (parsed) snapParsed = std::move(*parsed);
    }
    bool snapshotOk = false;
    if (snapParsed) {
        const Json *snapState = snapParsed->find("state");
        snapshotOk = snapState != nullptr && snapState->isObject() &&
                     snapState->find("entries") == nullptr &&
                     snapParsed->find("entriesHash") != nullptr;
    }
    check(snapshotOk, "storage.split.snapshot_excludes_entries");
    auto ro = Session::openReadOnly(dir.string());
    check(ro.has_value() && ro->state().seq == 5 && ro->state().effects.empty(),
          "storage.compact.readonly_from_checkpoint");
    if (ro) {
        check(ro->state().entries.size() == 2 && ro->state().entryOrder.size() == 2,
              "storage.compact.entries_from_entries_log");
        const auto taskIt = ro->state().tasks.find(task);
        check(taskIt != ro->state().tasks.end() && taskIt->second.status == "done",
              "storage.checkpoint.task_state_preserved");
    }
}

static void testDocHistoryAndCheckpoint() {
    const auto dir = tempDir("docs");
    seedSession(dir, "0190f0e0-0000-7000-8000-0000000000a2");
    const std::string big(6000, 'x');
    {
        auto session = Session::openWritable(dir.string(), LogConfig{1U << 20U, false},
                                             SnapshotConfig{1000000, 1ULL << 40, 1});
        check(session.has_value(), "storage.doc.open");
        if (!session) return;
        Json live = objectOf({{"status", Json("running")},
                              {"runId", Json("run-1")},
                              {"tools", Json::array()},
                              {"padding", Json(big)}});
        check(session->commit({Op{DocOp{"live", 1, live}}}).has_value(),
              "storage.doc.initial_commit");
        live.asObject().insert_or_assign("status", Json("idle"));
        check(session->commit({Op{DocOp{"live", 1, live}}}).has_value(),
              "storage.doc.update_commit");
        Json meta = objectOf({{"title", Json("t1")},
                              {"accessMode", Json("full")},
                              {"padding", Json(std::string(6000, 'm'))}});
        check(session->commit({Op{DocOp{"meta", 1, meta}}}).has_value(), "storage.doc.base_commit");
        meta.asObject().insert_or_assign("title", Json("t2"));
        check(session->commit({Op{DocOp{"meta", 1, meta}}}).has_value(),
              "storage.doc.delta_commit");
    }
    {
        check(std::filesystem::exists(dir / "commits-000001.log"), "storage.split.markers_file");
        const auto markersRaw =
            thinking::kernel::readWholeFile((dir / "commits-000001.log").string());
        check(markersRaw.has_value() && markersRaw->size() < 3000,
              "storage.split.marker_log_small");

        const auto latestPath = dir / "docs" / "live.log";
        check(std::filesystem::exists(latestPath), "storage.split.doc_log");
        const auto latestRaw = thinking::kernel::readWholeFile(latestPath.string());
        check(latestRaw.has_value() && lineCount(*latestRaw) == 2,
              "storage.split.doc_tail_two_records");
        if (latestRaw) {
            const auto firstNl = latestRaw->find('\n');
            const auto secondNl = firstNl == std::string::npos ? std::string::npos
                                                               : latestRaw->find('\n', firstNl + 1);
            if (firstNl != std::string::npos && secondNl != std::string::npos) {
                const std::string_view secondLine =
                    std::string_view(*latestRaw).substr(firstNl + 1, secondNl - firstNl - 1);
                auto second = thinking::kernel::parseJson(secondLine);
                const Json *op = second && second->find("op") ? second->find("op") : nullptr;
                const Json *opName = op != nullptr ? op->find("op") : nullptr;
                const Json *bodyOp = op != nullptr ? op->find("op") : nullptr;
                (void)bodyOp;
                check(opName != nullptr && opName->isString() &&
                          opName->asString() == "doc_patch" && secondLine.size() < 2000,
                      "storage.doc.delta_encoded_in_log");
            }
        }
        const auto historyPath = dir / "docs" / "meta.log";
        const auto historyRaw = thinking::kernel::readWholeFile(historyPath.string());
        check(historyRaw.has_value() && lineCount(*historyRaw) == 2 &&
                  historyRaw->contains("\"op\":\"doc_patch\""),
              "storage.split.doc_base_delta");
    }
    {
        auto compacted = Session::openWritable(dir.string(), LogConfig{1U << 20U, false},
                                               SnapshotConfig{1, 1ULL << 40, 1});
        check(compacted.has_value() && compacted->state().seq == 4,
              "storage.checkpoint.snapshot_written");
        check(std::filesystem::exists(dir / "base.json"), "storage.checkpoint.base_marker_written");
        check(std::filesystem::exists(dir / "snap-4.snap"), "storage.checkpoint.snapshot_file");
        check(!std::filesystem::exists(dir / "docs"),
              "storage.split.docs_tail_compacted_at_checkpoint");
        check(!std::filesystem::exists(dir / "docs" / "latest" / "live.json"),
              "storage.split.no_latest_doc_json");
        check(!std::filesystem::exists(dir / "docs" / "history" / "meta.log"),
              "storage.split.no_history_log");
        check(countBlobs(dir) == 2, "storage.split.snapshot_blob_gc_kept");
        std::error_code ec;
        bool oldLogs = false;
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
            const std::string name = entry.path().filename().string();
            if (name.starts_with("commits-") && entry.is_regular_file(ec) &&
                entry.file_size(ec) > 0) {
                oldLogs = true;
            }
        }
        check(!oldLogs, "storage.checkpoint.old_logs_reclaimed");
        if (compacted) {
            const auto it = compacted->state().docs.find("live");
            check(it != compacted->state().docs.end() &&
                      it->second.value.find("status")->asString() == "idle" &&
                      it->second.value.find("padding")->asString() == big,
                  "storage.doc.delta_folded_state");
            EntryOp entry;
            entry.kind = "user";
            entry.body = objectOf(
                {{"message", objectOf({{"role", Json("user")}, {"content", Json("after")}})}});
            check(compacted->commit({Op{entry}}).has_value(),
                  "storage.checkpoint.commit_after_base");
        }
    }
    auto ro = Session::openReadOnly(dir.string());
    check(ro.has_value() && ro->state().seq == 5 && ro->state().entries.size() == 1,
          "storage.checkpoint.readonly_snapshot_plus_tail");
}

static Op entryOpFor(const std::string &text) {
    EntryOp op;
    op.kind = "user";
    op.body = objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
    return Op{op};
}

static void appendRaw(const std::filesystem::path &path, std::string_view content) {
    std::ofstream file(path, std::ios::binary | std::ios::app);
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
}

static void testNonObjectDocRepeat() {
    const auto dir = tempDir("non-object-doc");
    seedSession(dir, "0190f0e0-0000-7000-8000-0000000000c1");
    {
        auto session = Session::openWritable(dir.string(), LogConfig{1U << 20U, false},
                                             SnapshotConfig{1000000, 1ULL << 40, 1});
        check(session.has_value(), "storage.nonobject.open");
        if (!session) return;
        const Json list = arrayOf({Json(1), Json(2), Json(3)});
        check(session->commit({Op{DocOp{"x.list", 1, list}}}).has_value(),
              "storage.nonobject.array_first");
        check(session->commit({Op{DocOp{"x.list", 1, list}}}).has_value(),
              "storage.nonobject.array_repeat");
        check(session->commit({Op{DocOp{"x.text", 1, Json("hello")}}}).has_value(),
              "storage.nonobject.scalar_first");
        check(session->commit({Op{DocOp{"x.text", 1, Json("hello")}}}).has_value(),
              "storage.nonobject.scalar_repeat");
    }
    {
        auto ro = Session::openReadOnly(dir.string());
        check(ro.has_value(), "storage.nonobject.reopen_readonly");
        if (ro) {
            const auto listIt = ro->state().docs.find("x.list");
            const auto textIt = ro->state().docs.find("x.text");
            check(listIt != ro->state().docs.end() && listIt->second.value.isArray() &&
                      listIt->second.value.asArray().size() == 3,
                  "storage.nonobject.array_preserved");
            check(textIt != ro->state().docs.end() && textIt->second.value.isString() &&
                      textIt->second.value.asString() == "hello",
                  "storage.nonobject.scalar_preserved");
        }
    }
    {
        auto rw = Session::openWritable(dir.string(), LogConfig{1U << 20U, false},
                                        SnapshotConfig{1000000, 1ULL << 40, 1});
        check(rw.has_value(), "storage.nonobject.reopen_writable");
        if (rw) {
            const Json next = arrayOf({Json(4), Json(5)});
            check(rw->commit({Op{DocOp{"x.list", 1, next}}}).has_value(),
                  "storage.nonobject.array_update");
        }
    }
    auto ro2 = Session::openReadOnly(dir.string());
    check(ro2.has_value() && ro2->state().docs.at("x.list").value.asArray().size() == 2,
          "storage.nonobject.array_updated");
}

static void testDocEncodingDeclaration() {
    const auto dir = tempDir("doc-encoding");
    seedSession(dir, "0190f0e0-0000-7000-8000-0000000000c2");
    DocCatalog catalog;
    catalog.declare("x.full", DocEncoding::Full);
    {
        auto session = Session::openWritable(dir.string(), LogConfig{1U << 20U, false},
                                             SnapshotConfig{1000000, 1ULL << 40, 1}, catalog);
        check(session.has_value(), "storage.encoding.open");
        if (!session) return;
        Json meta = objectOf({{"title", Json("a")}});
        check(session->commit({Op{DocOp{"meta", 1, meta}}}).has_value(),
              "storage.encoding.meta_first");
        meta.asObject().insert_or_assign("title", Json("b"));
        check(session->commit({Op{DocOp{"meta", 1, meta}}}).has_value(),
              "storage.encoding.meta_second");
        const Json inbox = arrayOf({Json(1)});
        check(session->commit({Op{DocOp{"inbox", 1, inbox}}}).has_value(),
              "storage.encoding.inbox_first");
        check(session->commit({Op{DocOp{"inbox", 1, inbox}}}).has_value(),
              "storage.encoding.inbox_second");
        const Json custom = objectOf({{"n", Json(1)}});
        check(session->commit({Op{DocOp{"x.full", 1, custom}}}).has_value(),
              "storage.encoding.custom_first");
        check(session->commit({Op{DocOp{"x.full", 1, custom}}}).has_value(),
              "storage.encoding.custom_second");
    }
    const auto metaRaw = thinking::kernel::readWholeFile((dir / "docs" / "meta.log").string());
    check(metaRaw.has_value() && metaRaw->contains("\"op\":\"doc_patch\""),
          "storage.encoding.core_delta");
    const auto inboxRaw = thinking::kernel::readWholeFile((dir / "docs" / "inbox.log").string());
    check(inboxRaw.has_value() && lineCount(*inboxRaw) == 2 &&
              !inboxRaw->contains("\"op\":\"doc_patch\""),
          "storage.encoding.core_full");
    const auto customRaw = thinking::kernel::readWholeFile((dir / "docs" / "x.full.log").string());
    check(customRaw.has_value() && lineCount(*customRaw) == 2 &&
              !customRaw->contains("\"op\":\"doc_patch\""),
          "storage.encoding.extension_full_declared");
}

static void testCachedReopenAfterSegmentRoll() {
    const auto root = tempDir("cache-roll");
    SessionStore store(root.string());
    const std::string id = "0190f0e0-0000-7000-8000-0000000000c3";
    check(store.createSession(id, 1700000000000).has_value(), "storage.cache_roll.create");
    {
        auto session = store.openWritable(id, LogConfig{320, false});
        check(session.has_value(), "storage.cache_roll.first_open");
        if (!session) return;
        for (int i = 0; i < 12; ++i) {
            check(session->commit({entryOpFor("roll-" + std::to_string(i))}).has_value(),
                  "storage.cache_roll.commit");
        }
        check(session->writer()->currentSegmentIndex() >= 2, "storage.cache_roll.rolled");
    }
    {
        auto session = store.openWritable(id, LogConfig{320, false});
        check(session.has_value(), "storage.cache_roll.reopen_cached");
        if (session) {
            check(session->state().seq == 12, "storage.cache_roll.cached_state");
            auto committed = session->commit({entryOpFor("after-cache-reopen")});
            check(committed.has_value() && committed->seq == 13,
                  "storage.cache_roll.commit_after_cache_reopen");
        }
    }
    auto ro = store.openReadOnly(id);
    check(ro.has_value() && ro->state().seq == 13 && ro->state().entries.size() == 13,
          "storage.cache_roll.reopen_after_cache_valid");
    auto reader = thinking::kernel::LogReader::openReadOnly(store.sessionPath(id));
    check(reader.has_value() && reader->commits().size() == 13 && !reader->truncated(),
          "storage.cache_roll.reader_contiguous");
}

static void testCachedTruncatedFlagCleared() {
    const auto root = tempDir("cache-truncated");
    SessionStore store(root.string());
    const std::string id = "0190f0e0-0000-7000-8000-0000000000c4";
    check(store.createSession(id, 1700000000000).has_value(), "storage.cache_trunc.create");
    {
        auto session = store.openWritable(id);
        check(session.has_value(), "storage.cache_trunc.seed_open");
        if (session) {
            check(session->commit({entryOpFor("one")}).has_value(), "storage.cache_trunc.seed1");
            check(session->commit({entryOpFor("two")}).has_value(), "storage.cache_trunc.seed2");
        }
    }
    appendRaw(root / id / "commits-000001.log", "{\"kind\":\"marker\",\"seq\":3");
    {
        auto session = store.openWritable(id);
        check(session.has_value() && session->truncated(),
              "storage.cache_trunc.repaired_truncated");
    }
    auto compacted =
        store.openWritable(id, LogConfig{1U << 20U, false}, SnapshotConfig{1, 1ULL << 40, 1});
    check(compacted.has_value() && !compacted->truncated(),
          "storage.cache_trunc.flag_cleared_after_cache_compaction");
}

static void testDegradedReadOnlyAfterSnapshotLoss() {
    const auto root = tempDir("degraded");
    SessionStore store(root.string());
    const std::string id = "0190f0e0-0000-7000-8000-0000000000c5";
    check(store.createSession(id, 1700000000000).has_value(), "storage.degraded.create");
    {
        auto session = store.openWritable(id);
        check(session.has_value(), "storage.degraded.seed_open");
        if (session) {
            check(session->commit({entryOpFor("degraded-one")}).has_value(),
                  "storage.degraded.seed1");
            check(session->commit({entryOpFor("degraded-two")}).has_value(),
                  "storage.degraded.seed2");
        }
    }
    {
        auto compacted =
            store.openWritable(id, LogConfig{1U << 20U, false}, SnapshotConfig{1, 1ULL << 40, 1});
        check(compacted.has_value() && compacted->state().seq == 2, "storage.degraded.checkpoint");
    }
    const auto snapPath = root / id / "snap-2.snap";
    check(std::filesystem::exists(snapPath), "storage.degraded.snapshot_written");
    check(thinking::kernel::writeAtomicFile(snapPath.string(), "garbage").has_value(),
          "storage.degraded.corrupt_snapshot");
    auto denied = store.openReadOnly(id);
    check(!denied.has_value() && denied.error().code == "log_corrupt",
          "storage.degraded.default_readonly_refused");
    auto ro = store.openReadOnly(id, {}, true);
    check(ro.has_value() && ro->readOnly() && ro->degraded() && ro->state().seq == 2 &&
              ro->state().entries.size() == 2,
          "storage.degraded.explicit_transcript");
    auto roDeniedAgain = store.openReadOnly(id);
    check(!roDeniedAgain.has_value() && roDeniedAgain.error().code == "log_corrupt",
          "storage.degraded.cached_not_reused_by_default");
    auto roCached = store.openReadOnly(id, {}, true);
    check(roCached.has_value() && roCached->degraded() && roCached->state().entries.size() == 2,
          "storage.degraded.readonly_cached");
    auto rw = store.openWritable(id);
    check(!rw.has_value() && rw.error().code == "log_corrupt", "storage.degraded.writable_refused");
}

static void testSnapshotLossBlocksParentChain() {
    const auto root = tempDir("degraded-parent");
    SessionStore store(root.string());
    const std::string parentId = "0190f0e0-0000-7000-8000-0000000000c6";
    const std::string childId = "0190f0e0-0000-7000-8000-0000000000c7";
    check(store.createSession(parentId, 1700000000000).has_value(),
          "storage.degraded_parent.create");
    {
        auto parent = store.openWritable(parentId);
        check(parent.has_value(), "storage.degraded_parent.seed_open");
        if (parent) {
            check(parent->commit({entryOpFor("parent-entry")}).has_value(),
                  "storage.degraded_parent.seed_entry");
            check(parent->commit({Op{DocOp{"meta", 1, objectOf({{"title", Json("Parent")}})}}})
                      .has_value(),
                  "storage.degraded_parent.seed_meta");
        }
    }
    {
        auto compacted = store.openWritable(parentId, LogConfig{1U << 20U, false},
                                            SnapshotConfig{1, 1ULL << 40, 1});
        check(compacted.has_value(), "storage.degraded_parent.checkpoint");
    }
    const auto snapPath = root / parentId / "snap-2.snap";
    check(thinking::kernel::writeAtomicFile(snapPath.string(), "garbage").has_value(),
          "storage.degraded_parent.corrupt_snapshot");
    check(store.createSession(childId, 1700000000000).has_value(),
          "storage.degraded_parent.create_child");
    {
        auto child = store.openWritable(childId);
        check(child.has_value(), "storage.degraded_parent.child_open");
        if (child) {
            const Json meta = objectOf({{"title", Json("Child")}, {"parent", Json(parentId)}});
            check(child->commit({Op{DocOp{"meta", 1, meta}}}).has_value(),
                  "storage.degraded_parent.child_meta");
        }
    }
    auto effective = thinking::kernel::effectiveSessionState(store, childId);
    check(!effective.has_value() && effective.error().code == "log_corrupt",
          "storage.degraded_parent.effective_state_rejected");
    auto forked = thinking::forkSession(store, parentId, std::nullopt, 1700000000000);
    check(!forked.has_value() && forked.error().code == "log_corrupt",
          "storage.degraded_parent.fork_rejected");
}

int main() {
    testBlobDedupAndEffectRetirement();
    testDocHistoryAndCheckpoint();
    testNonObjectDocRepeat();
    testDocEncodingDeclaration();
    testCachedReopenAfterSegmentRoll();
    testCachedTruncatedFlagCleared();
    testDegradedReadOnlyAfterSnapshotLoss();
    testSnapshotLossBlocksParentChain();
    return g_fail == 0 ? 0 : 1;
}
