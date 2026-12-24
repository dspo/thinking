#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/state/fold.h"

using thinking::kernel::createSessionDir;
using thinking::kernel::DocOp;
using thinking::kernel::EffectOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::LogConfig;
using thinking::kernel::LogHeader;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::Session;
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
    check(std::filesystem::exists(dir / "entries.log"), "storage.split.entries_log_after_cp");
    check(std::filesystem::exists(dir / "tasks.json"), "storage.split.tasks_current");
    check(!std::filesystem::exists(dir / "journals" / (task + ".jsonl")),
          "storage.journal.retired_at_checkpoint");
    check(!std::filesystem::exists(dir / "log-000001.seg"), "storage.split.no_legacy_segment");
    auto ro = Session::openReadOnly(dir.string());
    check(ro.has_value() && ro->state().seq == 5 && ro->state().effects.empty(),
          "storage.compact.readonly_from_checkpoint");
    if (ro) {
        const auto tasksJson = thinking::kernel::readWholeFile((dir / "tasks.json").string());
        std::optional<Json> parsed;
        if (tasksJson) {
            auto value = thinking::kernel::parseJson(*tasksJson);
            if (value) parsed = std::move(*value);
        }
        const Json *taskObj =
            parsed && parsed->find("tasks") ? parsed->find("tasks")->find(task) : nullptr;
        check(taskObj != nullptr && taskObj->find("status") != nullptr &&
                  taskObj->find("status")->asString() == "done",
              "storage.split.tasks_current_value");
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
        check(session->commit({Op{DocOp{"meta", 1, meta}}}).has_value(),
              "storage.doc.rewindable_base_commit");
        meta.asObject().insert_or_assign("title", Json("t2"));
        check(session->commit({Op{DocOp{"meta", 1, meta}}}).has_value(),
              "storage.doc.rewindable_delta_commit");
    }
    {
        check(std::filesystem::exists(dir / "commits-000001.log"), "storage.split.markers_file");
        const auto markersRaw =
            thinking::kernel::readWholeFile((dir / "commits-000001.log").string());
        check(markersRaw.has_value() && markersRaw->size() < 3000,
              "storage.split.marker_log_small");

        const auto latestPath = dir / "docs" / "latest" / "live.log";
        check(std::filesystem::exists(latestPath), "storage.split.latest_doc_log");
        const auto latestRaw = thinking::kernel::readWholeFile(latestPath.string());
        check(latestRaw.has_value() && lineCount(*latestRaw) == 2,
              "storage.split.latest_doc_tail_two_records");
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
        const auto historyPath = dir / "docs" / "history" / "meta.log";
        const auto historyRaw = thinking::kernel::readWholeFile(historyPath.string());
        check(historyRaw.has_value() && lineCount(*historyRaw) == 2 &&
                  historyRaw->contains("\"op\":\"doc_patch\""),
              "storage.split.rewindable_base_delta");
    }
    {
        auto compacted = Session::openWritable(dir.string(), LogConfig{1U << 20U, false},
                                               SnapshotConfig{1, 1ULL << 40, 1});
        check(compacted.has_value() && compacted->state().seq == 4,
              "storage.checkpoint.snapshot_written");
        check(std::filesystem::exists(dir / "base.json"), "storage.checkpoint.base_marker_written");
        check(std::filesystem::exists(dir / "snap-4.snap"), "storage.checkpoint.snapshot_file");
        const auto latestLive =
            thinking::kernel::readWholeFile((dir / "docs" / "latest" / "live.json").string());
        std::optional<Json> latestParsed;
        if (latestLive) {
            auto value = thinking::kernel::parseJson(*latestLive);
            if (value) latestParsed = std::move(*value);
        }
        check(latestParsed && latestParsed->find("value") != nullptr &&
                  latestParsed->find("value")->find("status") != nullptr &&
                  latestParsed->find("value")->find("status")->asString() == "idle",
              "storage.split.latest_current_json_after_checkpoint");
        check(!std::filesystem::exists(dir / "docs" / "latest" / "live.log"),
              "storage.split.latest_log_compacted");
        check(std::filesystem::exists(dir / "docs" / "history" / "meta.log"),
              "storage.split.rewindable_history_retained");
        check(countBlobs(dir) == 2, "storage.split.rewindable_history_blob_gc_kept");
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

int main() {
    testBlobDedupAndEffectRetirement();
    testDocHistoryAndCheckpoint();
    return g_fail == 0 ? 0 : 1;
}
