#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "kernel/commit/builder.h"
#include "kernel/common/hash.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/format.h"
#include "kernel/log/open.h"
#include "kernel/log/reader.h"
#include "kernel/log/snapshot.h"
#include "kernel/log/writer.h"
#include "kernel/state/fold.h"

using thinking::kernel::CommitBuilder;
using thinking::kernel::createSessionDir;
using thinking::kernel::DocOp;
using thinking::kernel::entriesStateHash;
using thinking::kernel::EntryOp;
using thinking::kernel::Error;
using thinking::kernel::fold;
using thinking::kernel::Json;
using thinking::kernel::listSnapshotSeqs;
using thinking::kernel::LogCommit;
using thinking::kernel::LogConfig;
using thinking::kernel::LogHeader;
using thinking::kernel::LogReader;
using thinking::kernel::LogWriter;
using thinking::kernel::mutableStateHash;
using thinking::kernel::mutableStateToJson;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::readSnapshotFile;
using thinking::kernel::Session;
using thinking::kernel::SessionStore;
using thinking::kernel::SnapshotConfig;
using thinking::kernel::stateHash;
using thinking::kernel::writeAtomicFile;
using thinking::kernel::writeSnapshotFile;
using thinking::kernel::xxh3_hex;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static Json userBody(const std::string &text) {
    return objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
}

static Op entryOp(const std::string &text) {
    EntryOp op;
    op.kind = "user";
    op.body = userBody(text);
    return Op{op};
}

static std::string tempDir(const std::string &tag) {
    const auto dir = std::filesystem::temp_directory_path() / ("thinking-snap-test-" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir.string();
}

static std::string newSession(const std::string &tag, int commits,
                              std::vector<LogCommit> *outCommits = nullptr) {
    const std::string dir = tempDir(tag);
    check(createSessionDir(dir, LogHeader{1, "0190f0e0-0000-7000-8000-000000000001", 1700000000000})
              .has_value(),
          "snap.session.create");
    auto writer = LogWriter::open(dir, LogConfig{1U << 20U, false});
    if (!writer) return dir;
    CommitBuilder builder(**writer, thinking::kernel::SessionState{},
                          [] { return 1700000000000LL; });
    for (int i = 0; i < commits; ++i) {
        auto result = builder.commit({entryOp("entry-" + std::to_string(i))});
        if (!result) {
            std::printf("DEBUG setup commit failed %s\n", result.error().message.c_str());
        }
    }
    (**writer).close();
    if (outCommits != nullptr) {
        auto reader = LogReader::openReadOnly(dir);
        if (reader) *outCommits = reader->commits();
    }
    return dir;
}

using DirFingerprint = std::map<std::string, std::string>;

static DirFingerprint fingerprint(const std::string &dir) {
    DirFingerprint result;
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        const std::string name = entry.path().filename().string();
        auto content = thinking::kernel::readWholeFile(entry.path().string());
        const std::string bytes = content ? *content : std::string();
        const auto mtime =
            std::filesystem::last_write_time(entry.path()).time_since_epoch().count();
        result.emplace(name, xxh3_hex(bytes) + ":" + std::to_string(static_cast<long long>(mtime)));
    }
    return result;
}

static void testSnapshotEncodeAndValidate() {
    const std::string dir = newSession("encode", 2);
    auto reader = LogReader::openReadOnly(dir);
    check(reader.has_value() && reader->commits().size() == 2, "snap.setup.reader");
    if (!reader) return;
    auto state = fold(reader->commits());
    check(state.has_value(), "snap.setup.fold");
    if (!state) return;
    const LogHeader header = reader->header();
    auto encoded = thinking::kernel::encodeSnapshot(header, *state);
    check(encoded.has_value(), "snap.encode.ok");
    if (encoded) {
        auto json = thinking::kernel::parseJson(*encoded);
        const Json *snapState = json ? json->find("state") : nullptr;
        check(json.has_value() && json->find("kind")->asString() == "snapshot" &&
                  json->find("v")->asInt() == 1 && json->find("format")->asInt() == 1 &&
                  json->find("sessionId")->asString() == header.sessionId &&
                  json->find("seq")->asInt() == 2 &&
                  json->find("stateHash")->asString() == mutableStateHash(*state) &&
                  json->find("entriesHash")->asString() == entriesStateHash(*state) &&
                  snapState != nullptr && snapState->isObject() &&
                  snapState->find("entries") == nullptr &&
                  snapState->find("entryOrder") == nullptr && snapState->find("head") == nullptr,
              "snap.encode.fields");
        auto decoded = thinking::kernel::decodeSnapshot(header, *encoded);
        check(decoded.has_value() && decoded->seq == 2 &&
                  thinking::kernel::canonical(mutableStateToJson(decoded->state)) ==
                      thinking::kernel::canonical(mutableStateToJson(*state)) &&
                  decoded->entriesHash == entriesStateHash(*state),
              "snap.decode.roundtrip");
        std::string tampered = *encoded;
        const std::size_t pos = tampered.find(mutableStateHash(*state));
        if (pos != std::string::npos) tampered[pos] = tampered[pos] == '0' ? '1' : '0';
        auto badHash = thinking::kernel::decodeSnapshot(header, tampered);
        check(!badHash.has_value() && badHash.error().code == "snapshot_mismatch",
              "snap.decode.bad_hash_rejected");
        LogHeader wrongSession = header;
        wrongSession.sessionId = "0190f0e0-0000-7000-8000-000000000099";
        auto wrongId = thinking::kernel::decodeSnapshot(wrongSession, *encoded);
        check(!wrongId.has_value() && wrongId.error().code == "snapshot_mismatch",
              "snap.decode.wrong_session_rejected");
        LogHeader wrongFormat = header;
        wrongFormat.format = 2;
        auto badFormat = thinking::kernel::decodeSnapshot(wrongFormat, *encoded);
        check(!badFormat.has_value(), "snap.decode.wrong_format_rejected");
    }
    check(writeSnapshotFile(dir, header, *state).has_value(), "snap.write.file");
    auto readBack = readSnapshotFile(dir, header, 2);
    check(readBack.has_value() && readBack->seq == 2 &&
              thinking::kernel::canonical(mutableStateToJson(readBack->state)) ==
                  thinking::kernel::canonical(mutableStateToJson(*state)) &&
              readBack->entriesHash == entriesStateHash(*state),
          "snap.read.file_roundtrip");
    // filename seq mismatch
    const std::string wrongName = (std::filesystem::path(dir) / "snap-9.snap").string();
    check(writeAtomicFile(wrongName, *encoded).has_value(), "snap.write.wrong_name");
    auto wrongFileName = readSnapshotFile(dir, header, 9);
    check(!wrongFileName.has_value() && wrongFileName.error().code == "snapshot_mismatch",
          "snap.read.filename_seq_mismatch");
    std::filesystem::remove(wrongName);
}

static void testOpenUsesSnapshotAndFallback() {
    std::vector<LogCommit> commits;
    const std::string dir = newSession("open", 4, &commits);
    auto full = fold(commits);
    check(full.has_value(), "snap.open.full_fold");
    if (!full) return;
    const LogHeader header{1, "0190f0e0-0000-7000-8000-000000000001", 1700000000000};
    std::vector<LogCommit> prefix(commits.begin(), commits.begin() + 2);
    auto midState = fold(prefix);
    check(midState.has_value(), "snap.open.mid_fold");
    if (!midState) return;
    check(writeSnapshotFile(dir, header, *midState).has_value(), "snap.open.write_mid");

    auto ro = Session::openReadOnly(dir);
    check(ro.has_value() && ro->usedSnapshot() && ro->snapshotSeq() == 2 &&
              thinking::kernel::canonicalState(ro->state()) ==
                  thinking::kernel::canonicalState(*full),
          "snap.open.readonly_uses_snapshot_plus_tail");

    // Corrupt the newest snapshot (seq 3) with bad hash; fall back to valid seq 2.
    auto prefix3 = std::vector<LogCommit>(commits.begin(), commits.begin() + 3);
    auto state3 = fold(prefix3);
    check(state3.has_value(), "snap.open.state3");
    if (state3) {
        auto encoded3 = thinking::kernel::encodeSnapshot(header, *state3);
        check(encoded3.has_value(), "snap.open.encode3");
        if (encoded3) {
            std::string bad = *encoded3;
            const std::size_t pos = bad.find(mutableStateHash(*state3));
            if (pos != std::string::npos) bad[pos] = bad[pos] == '0' ? '1' : '0';
            check(writeAtomicFile((std::filesystem::path(dir) / "snap-3.snap").string(), bad)
                      .has_value(),
                  "snap.open.write_bad3");
            auto ro2 = Session::openReadOnly(dir);
            check(ro2.has_value() && ro2->usedSnapshot() && ro2->snapshotSeq() == 2 &&
                      thinking::kernel::canonicalState(ro2->state()) ==
                          thinking::kernel::canonicalState(*full),
                  "snap.open.bad_newest_falls_back_to_next_valid");
        }
    }

    // Future snapshot ignored.
    {
        thinking::kernel::SessionState future = *full;
        future.seq = 999;
        check(writeSnapshotFile(dir, header, future).has_value(), "snap.open.write_future");
        auto ro3 = Session::openReadOnly(dir);
        check(ro3.has_value() && ro3->usedSnapshot() && ro3->snapshotSeq() == 2 &&
                  thinking::kernel::canonicalState(ro3->state()) ==
                      thinking::kernel::canonicalState(*full),
              "snap.open.future_snapshot_ignored");
        std::filesystem::remove(std::filesystem::path(dir) / "snap-999.snap");
    }

    // All snapshots invalid -> full fold fallback.
    std::filesystem::remove(std::filesystem::path(dir) / "snap-2.snap");
    {
        auto encoded3 = thinking::kernel::encodeSnapshot(header, *state3);
        if (encoded3) {
            check(writeAtomicFile((std::filesystem::path(dir) / "snap-3.snap").string(), "garbage")
                      .has_value(),
                  "snap.open.write_garbage3");
        }
        auto ro4 = Session::openReadOnly(dir);
        check(ro4.has_value() && !ro4->usedSnapshot() && ro4->snapshotSeq() == std::nullopt &&
                  thinking::kernel::canonicalState(ro4->state()) ==
                      thinking::kernel::canonicalState(*full),
              "snap.open.invalid_only_falls_back_full_fold");
    }
}

static void testReadonlyPurityAndCleanup() {
    std::vector<LogCommit> commits;
    const std::string dir = newSession("purity", 3, &commits);
    const LogHeader header{1, "0190f0e0-0000-7000-8000-000000000001", 1700000000000};
    for (int i = 1; i <= 3; ++i) {
        std::vector<LogCommit> prefix(commits.begin(), commits.begin() + i);
        auto state = fold(prefix);
        check(state.has_value() && writeSnapshotFile(dir, header, *state).has_value(),
              "snap.purity.seed_snapshot");
    }
    check(listSnapshotSeqs(dir).size() == 3, "snap.purity.three_snapshots");
    std::filesystem::remove(std::filesystem::path(dir) / "write.lock");
    const DirFingerprint before = fingerprint(dir);
    auto ro = Session::openReadOnly(dir);
    check(ro.has_value() && ro->snapshotSeq() == 3, "snap.purity.readonly_opens_latest");
    const DirFingerprint after = fingerprint(dir);
    check(before == after, "snap.purity.readonly_does_not_touch_any_file");
    check(!std::filesystem::exists(std::filesystem::path(dir) / "write.lock"),
          "snap.purity.readonly_no_lock_file");

    // Writable open cleans oldest, keeps latest 2.
    auto rw = Session::openWritable(dir, LogConfig{1U << 20U, false},
                                    SnapshotConfig{1000000, 1ULL << 40, 2});
    check(rw.has_value(), "snap.cleanup.writable_open");
    check(listSnapshotSeqs(dir) == std::vector<std::uint64_t>({2, 3}),
          "snap.cleanup.keeps_latest_two");
}

static void testSnapshotTriggerAndCleanup() {
    {
        std::vector<LogCommit> commits;
        const std::string dir = newSession("trigger", 4, &commits);
        check(listSnapshotSeqs(dir).empty(), "snap.trigger.initially_none");
        {
            auto rw = Session::openWritable(dir, LogConfig{1U << 20U, false},
                                            SnapshotConfig{3, 1ULL << 40, 2});
            check(rw.has_value(), "snap.trigger.open_writable");
            check(listSnapshotSeqs(dir) == std::vector<std::uint64_t>({4}),
                  "snap.trigger.interval_writes_snapshot");
        }
        // Reopen does not rewrite same seq; read-only uses it.
        auto ro = Session::openReadOnly(dir);
        check(ro.has_value() && ro->usedSnapshot() && ro->snapshotSeq() == 4,
              "snap.trigger.reopen_readonly_uses_snapshot");
        // Append two more commits.
        {
            auto rw2 = Session::openWritable(dir, LogConfig{1U << 20U, false},
                                             SnapshotConfig{2, 1ULL << 40, 2});
            check(rw2.has_value(), "snap.trigger.reopen_writable");
            if (rw2) {
                check(rw2->commit({entryOp("more-1")}).has_value(), "snap.trigger.commit5");
                check(rw2->commit({entryOp("more-2")}).has_value(), "snap.trigger.commit6");
            }
        }
        auto rw3 = Session::openWritable(dir, LogConfig{1U << 20U, false},
                                         SnapshotConfig{2, 1ULL << 40, 2});
        check(rw3.has_value(), "snap.trigger.open_after_append");
        check(listSnapshotSeqs(dir) == std::vector<std::uint64_t>({4, 6}),
              "snap.trigger.second_interval_snapshot");
        auto roFinal = Session::openReadOnly(dir);
        check(roFinal.has_value() && roFinal->state().seq == 6 && roFinal->snapshotSeq() == 6,
              "snap.trigger.final_uses_snapshot");
    }
    {
        const std::string dir = newSession("bytes", 2);
        auto rw =
            Session::openWritable(dir, LogConfig{1U << 20U, false}, SnapshotConfig{1000000, 1, 2});
        check(rw.has_value(), "snap.bytes.open_writable");
        check(listSnapshotSeqs(dir) == std::vector<std::uint64_t>({2}),
              "snap.bytes.threshold_triggers_snapshot");
        if (rw) {
            check(rw->commit({entryOp("after-snapshot")}).has_value(),
                  "snap.bytes.commit_after_snapshot");
        }
    }
    {
        const std::string dir = newSession("bytes-no-churn", 2);
        {
            auto rw = Session::openWritable(dir, LogConfig{1U << 20U, false},
                                            SnapshotConfig{1000000, 1, 2});
            check(rw.has_value(), "snap.bytes.no_churn_first_open");
            if (rw) {
                check(rw->commit({entryOp("after-snapshot")}).has_value(),
                      "snap.bytes.no_churn_commit");
            }
        }
        // 已有有效快照后，尾部提交不应因日志总字节数再次触发整份快照重写；
        // 否则每个新提交后的 openWritable 都会重写一份数 MB 快照。
        auto rw2 = Session::openWritable(dir, LogConfig{1U << 20U, false},
                                         SnapshotConfig{1000000, 1ULL << 40, 2});
        check(rw2.has_value(), "snap.bytes.no_churn_reopen");
        check(listSnapshotSeqs(dir) == std::vector<std::uint64_t>({2}),
              "snap.bytes.no_churn_no_rewrite");
        auto ro = Session::openReadOnly(dir);
        check(ro.has_value() && ro->usedSnapshot() && ro->snapshotSeq() == 2 &&
                  ro->state().seq == 3 && ro->state().entries.size() == 3,
              "snap.bytes.no_churn_reopen_state");
    }
}

static void testSessionStore() {
    const std::string root = tempDir("store");
    SessionStore store(root);
    check(store.createSession("0190f0e0-0000-7000-8000-000000000001", 1700000000000).has_value(),
          "snap.store.create1");
    check(store.createSession("0190f0e0-0000-7000-8000-000000000002", 1700000000000).has_value(),
          "snap.store.create2");
    auto dup = store.createSession("0190f0e0-0000-7000-8000-000000000001", 1700000000000);
    check(!dup.has_value() && dup.error().code == "already_exists", "snap.store.duplicate");
    auto badId = store.createSession("../escape", 1700000000000);
    check(!badId.has_value() && badId.error().code == "invalid_session_id",
          "snap.store.path_escape_rejected");
    // Invalid directory (missing header) skipped.
    std::filesystem::create_directories(std::filesystem::path(root) / "broken");
    auto listed = store.listSessions();
    check(listed.has_value() && listed->size() == 2 &&
              (*listed)[0] == "0190f0e0-0000-7000-8000-000000000001" &&
              (*listed)[1] == "0190f0e0-0000-7000-8000-000000000002",
          "snap.store.list_valid_headers_sorted");
    auto missing = store.openReadOnly("0190f0e0-0000-7000-8000-000000000099");
    check(!missing.has_value() && missing.error().code == "not_found", "snap.store.missing");
    auto opened = store.openWritable("0190f0e0-0000-7000-8000-000000000001");
    check(opened.has_value() && opened->state().seq == 0, "snap.store.open_empty_session");
    if (opened) {
        check(opened->commit({entryOp("first")}).has_value(), "snap.store.commit");
    }
    auto ro = store.openReadOnly("0190f0e0-0000-7000-8000-000000000001");
    check(ro.has_value() && ro->state().seq == 1, "snap.store.reopen_read");
    check(!ro->commit({entryOp("nope")}).has_value(), "snap.store.readonly_commit_rejected");
    if (ro) {
        auto res = ro->commit({entryOp("nope")});
        check(!res.has_value() && res.error().code == "read_only",
              "snap.store.readonly_error_code");
    }
    auto writeRo = store.openReadOnly("0190f0e0-0000-7000-8000-000000000002");
    check(writeRo.has_value(), "snap.store.open_readonly_second");
    if (writeRo) {
        auto res = writeRo->commit({entryOp("x")});
        check(!res.has_value() && res.error().code == "read_only", "snap.store.write_denied_ro");
    }
}

static void testStoreCacheCoherence() {
    const std::string root = tempDir("store-cache");
    SessionStore store(root);
    const std::string id = "0190f0e0-0000-7000-8000-000000000011";
    check(store.createSession(id, 1700000000000).has_value(), "snap.cache.create");
    {
        auto ro0 = store.openReadOnly(id);
        check(ro0.has_value() && ro0->state().seq == 0, "snap.cache.initial_read");
    }

    // 绕过 store 的外部写入应通过指纹变化被检测到。
    {
        auto direct = Session::openWritable(store.sessionPath(id));
        check(direct.has_value() && direct->commit({entryOp("external-1")}).has_value(),
              "snap.cache.external_commit");
    }
    {
        auto ro1 = store.openReadOnly(id);
        check(ro1.has_value() && ro1->state().seq == 1 && ro1->commits().size() == 1,
              "snap.cache.external_change_detected");
    }

    // store 自己的可写打开命中缓存后提交；随后只读命中应看到更新后的状态/提交数。
    {
        auto rw = store.openWritable(id);
        check(rw.has_value() && rw->state().seq == 1, "snap.cache.writable_hit");
        if (rw) {
            check(rw->commit({entryOp("store-2")}).has_value(), "snap.cache.commit_2");
        }
    }
    {
        auto ro2 = store.openReadOnly(id);
        check(ro2.has_value() && ro2->state().seq == 2 && ro2->commits().size() == 2,
              "snap.cache.published_write_visible");
    }

    {
        auto direct = Session::openWritable(store.sessionPath(id));
        check(direct.has_value() && direct->commit({entryOp("external-3")}).has_value(),
              "snap.cache.external_commit_3");
    }
    {
        auto ro3 = store.openReadOnly(id);
        check(ro3.has_value() && ro3->state().seq == 3 && ro3->commits().size() == 3,
              "snap.cache.external_change_after_publish");
    }
}

int main() {
    testSnapshotEncodeAndValidate();
    testOpenUsesSnapshotAndFallback();
    testReadonlyPurityAndCleanup();
    testSnapshotTriggerAndCleanup();
    testSessionStore();
    testStoreCacheCoherence();
    return g_fail == 0 ? 0 : 1;
}
