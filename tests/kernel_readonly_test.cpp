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
using thinking::kernel::fold;
using thinking::kernel::Json;
using thinking::kernel::LogConfig;
using thinking::kernel::LogHeader;
using thinking::kernel::LogReader;
using thinking::kernel::LogWriter;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::Session;
using thinking::kernel::SessionStore;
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
    thinking::kernel::EntryOp op;
    op.kind = "user";
    op.body = userBody(text);
    return Op{op};
}

static std::filesystem::path tempDir(const std::string &tag) {
    const auto dir = std::filesystem::temp_directory_path() / ("thinking-readonly-test-" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

using Fingerprint = std::map<std::string, std::string>;

static Fingerprint fingerprint(const std::filesystem::path &dir) {
    Fingerprint result;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(dir)) {
        const std::string rel = std::filesystem::relative(entry.path(), dir).string();
        if (entry.is_directory()) {
            result.emplace(rel + "/", "dir");
            continue;
        }
        auto content = thinking::kernel::readWholeFile(entry.path().string());
        const std::string bytes = content ? *content : std::string();
        const auto mtime =
            std::filesystem::last_write_time(entry.path()).time_since_epoch().count();
        result.emplace(rel, xxh3_hex(bytes) + ":" + std::to_string(static_cast<long long>(mtime)));
    }
    return result;
}

static std::filesystem::path makeSession(const std::string &tag, bool withSnapshotAndJunk) {
    const auto dir = tempDir(tag);
    const LogHeader header{1, "0190f0e0-0000-7000-8000-000000000011", 1700000000000};
    check(createSessionDir(dir.string(), header).has_value(), "readonly.session.create");
    {
        auto writer = LogWriter::open(dir.string(), LogConfig{1U << 20U, false});
        if (writer) {
            CommitBuilder builder(**writer, thinking::kernel::SessionState{},
                                  [] { return 1700000000000LL; });
            check(builder.commit({entryOp("hello")}).has_value(), "readonly.commit1");
            check(builder.commit({entryOp("world")}).has_value(), "readonly.commit2");
            (**writer).close();
        }
    }
    if (withSnapshotAndJunk) {
        auto cleanReader = LogReader::openReadOnly(dir.string());
        if (cleanReader) {
            auto mid = fold(cleanReader->commits());
            if (mid) {
                check(writeSnapshotFile(dir.string(), header, *mid).has_value(),
                      "readonly.seed_snapshot");
            }
        }
    }
    std::filesystem::remove(dir / "write.lock");
    if (withSnapshotAndJunk) {
        auto seg = dir / "commits-000001.log";
        auto content = thinking::kernel::readWholeFile(seg.string());
        if (content) {
            check(thinking::kernel::writeAtomicFile(seg.string(), *content + "{\"kind\":\"commit\"")
                      .has_value(),
                  "readonly.seed_junk");
        }
    }
    return dir;
}

static void testReadOnlyNeverWrites() {
    const auto dir = makeSession("clean", true);
    const Fingerprint before = fingerprint(dir);
    auto ro = Session::openReadOnly(dir.string());
    check(ro.has_value(), "readonly.open_torn_session");
    if (ro) {
        check(ro->truncated(), "readonly.torn_flag");
        check(ro->state().seq == 2, "readonly.state_is_valid_prefix");
        check(ro->usedSnapshot(), "readonly.used_snapshot");
    }
    auto direct = LogReader::openReadOnly(dir.string());
    check(direct.has_value(), "readonly.log_reader_open");
    const Fingerprint after = fingerprint(dir);
    check(before == after, "readonly.files_bytes_mtime_unchanged");
    check(!std::filesystem::exists(dir / "write.lock"), "readonly.no_write_lock_created");

    // Multiple read-only opens remain pure.
    auto ro2 = Session::openReadOnly(dir.string());
    check(ro2.has_value() && fingerprint(dir) == before, "readonly.second_open_still_pure");
}

static void testReadOnlyCleanSnapshotPurity() {
    const auto cleanDir = tempDir("snapshot-clean");
    const LogHeader header{1, "0190f0e0-0000-7000-8000-000000000012", 1700000000000};
    check(createSessionDir(cleanDir.string(), header).has_value(), "readonly.clean.create");
    {
        auto writer = LogWriter::open(cleanDir.string(), LogConfig{1U << 20U, false});
        if (writer) {
            CommitBuilder builder(**writer, thinking::kernel::SessionState{},
                                  [] { return 1700000000000LL; });
            check(builder.commit({entryOp("one")}).has_value(), "readonly.clean.commit1");
            check(builder.commit({entryOp("two")}).has_value(), "readonly.clean.commit2");
            check(builder.commit({entryOp("three")}).has_value(), "readonly.clean.commit3");
            (**writer).close();
        }
    }
    auto reader = LogReader::openReadOnly(cleanDir.string());
    if (reader) {
        auto state = fold(reader->commits());
        if (state) {
            check(writeSnapshotFile(cleanDir.string(), header, *state).has_value(),
                  "readonly.clean.snapshot");
        }
    }
    std::filesystem::remove(cleanDir / "write.lock");
    const Fingerprint before = fingerprint(cleanDir);
    auto ro = Session::openReadOnly(cleanDir.string());
    check(ro.has_value() && ro->usedSnapshot() && ro->state().seq == 3,
          "readonly.clean.open_with_snapshot");
    check(fingerprint(cleanDir) == before, "readonly.clean.unchanged");
}

static void testReadOnlyListDoesNotMutate() {
    const auto root = tempDir("store-root");
    const LogHeader header{1, "0190f0e0-0000-7000-8000-000000000013", 1700000000000};
    check(
        thinking::kernel::createSessionDir((root / header.sessionId).string(), header).has_value(),
        "readonly.store.create");
    SessionStore store(root.string());
    const Fingerprint before = fingerprint(root);
    auto ids = store.listSessions();
    check(ids.has_value() && ids->size() == 1 && (*ids)[0] == header.sessionId,
          "readonly.store.list_ok");
    auto ro = store.openReadOnly(header.sessionId);
    check(ro.has_value(), "readonly.store.open_ok");
    check(fingerprint(root) == before, "readonly.store.list_open_unchanged");
}

int main() {
    testReadOnlyNeverWrites();
    testReadOnlyCleanSnapshotPurity();
    testReadOnlyListDoesNotMutate();
    return g_fail == 0 ? 0 : 1;
}
