#include <algorithm>
#include <cstdio>
#include <filesystem>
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
using thinking::kernel::fold;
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
    const LogHeader header{1, id, 1700000000000};
    check(createSessionDir(dir.string(), header).has_value(), "storage.seed_session");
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

static void testBlobDedupAndEffectRetirement() {
    const auto dir = tempDir("blobs");
    seedSession(dir, "0190f0e0-0000-7000-8000-0000000000a1");
    const std::string shared(5000, 'b');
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

        const std::string task = taskId(session->state().seq + 1, 0);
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
        TaskOp done;
        done.type = "done";
        done.id = task;
        check(session->commit({Op{done}}).has_value(), "storage.effect.task_done");
        check(session->state().effects.empty(), "storage.effect.retired_on_terminal");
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
    // Checkpoint GC keeps only blobs referenced by the compact snapshot (the shared string).
    check(countBlobs(dir) == 1, "storage.compact.gc_retired_effect_blob");
    auto ro = Session::openReadOnly(dir.string());
    check(ro.has_value() && ro->state().seq == 5 && ro->state().effects.empty(),
          "storage.compact.readonly_from_checkpoint");
}

static void testDocDeltaAndLogCheckpoint() {
    const auto dir = tempDir("docs");
    seedSession(dir, "0190f0e0-0000-7000-8000-0000000000a2");
    std::string big(6000, 'x');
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
    }
    {
        const auto seg = dir / "log-000001.seg";
        auto raw = thinking::kernel::readWholeFile(seg.string());
        check(raw.has_value(), "storage.doc.log_read");
        if (raw) {
            const auto firstNl = raw->find('\n');
            const auto secondNl =
                firstNl == std::string::npos ? std::string::npos : raw->find('\n', firstNl + 1);
            check(firstNl != std::string::npos && secondNl != std::string::npos,
                  "storage.doc.two_lines");
            const std::string_view secondLine =
                std::string_view(*raw).substr(firstNl + 1, secondNl - firstNl - 1);
            auto second = thinking::kernel::parseJson(secondLine);
            const Json *ops = second ? second->find("ops") : nullptr;
            const Json *opName = nullptr;
            if (ops != nullptr && ops->isArray() && !ops->asArray().empty()) {
                opName = ops->asArray().front().find("op");
            }
            check(opName != nullptr && opName->isString() && opName->asString() == "doc_patch" &&
                      secondLine.size() < 2000,
                  "storage.doc.delta_encoded_in_log");
        }
    }
    {
        auto compacted = Session::openWritable(dir.string(), LogConfig{1U << 20U, false},
                                               SnapshotConfig{1, 1ULL << 40, 1});
        check(compacted.has_value() && compacted->state().seq == 2,
              "storage.checkpoint.snapshot_written");
        check(std::filesystem::exists(dir / "base.json"), "storage.checkpoint.base_marker_written");
        check(std::filesystem::exists(dir / "snap-2.snap"), "storage.checkpoint.snapshot_file");
        std::error_code ec;
        bool oldLogs = false;
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
            const std::string name = entry.path().filename().string();
            if (name.starts_with("log-") && entry.is_regular_file(ec) && entry.file_size(ec) > 0) {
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
    check(ro.has_value() && ro->state().seq == 3 && ro->state().entries.size() == 1,
          "storage.checkpoint.readonly_snapshot_plus_tail");
}

int main() {
    testBlobDedupAndEffectRetirement();
    testDocDeltaAndLogCheckpoint();
    return g_fail == 0 ? 0 : 1;
}
