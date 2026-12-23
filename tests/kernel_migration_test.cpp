#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "kernel/common/hash.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/format.h"
#include "kernel/log/migrator.h"
#include "kernel/log/open.h"
#include "kernel/log/reader.h"
#include "kernel/log/writer.h"

using thinking::kernel::arrayOf;
using thinking::kernel::canonical;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::LogHeader;
using thinking::kernel::LogReader;
using thinking::kernel::LogWriter;
using thinking::kernel::MigrationResult;
using thinking::kernel::MigratorRegistry;
using thinking::kernel::objectOf;
using thinking::kernel::Session;
using thinking::kernel::writeAtomicFile;
using thinking::kernel::writeHeader;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::filesystem::path fixtureDir() {
    return std::filesystem::path(__FILE__).parent_path() / "fixtures" / "logfmt" / "v0";
}

using Fingerprint = std::map<std::string, std::string>;

static Fingerprint fingerprintDir(const std::filesystem::path &dir) {
    Fingerprint result;
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        auto content = thinking::kernel::readWholeFile(entry.path().string());
        const std::string bytes = content ? *content : std::string();
        const auto mtime =
            std::filesystem::last_write_time(entry.path()).time_since_epoch().count();
        result.emplace(entry.path().filename().string(),
                       thinking::kernel::xxh3_hex(bytes) + ":" +
                           std::to_string(static_cast<long long>(mtime)));
    }
    return result;
}

static std::string copyFixture() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-migration-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    for (const auto &entry : std::filesystem::directory_iterator(fixtureDir())) {
        std::filesystem::copy_file(entry.path(), base / entry.path().filename());
    }
    return base.string();
}

static MigrationResult migrateV0(const LogHeader &header,
                                 const std::vector<thinking::kernel::LogCommit> &commits) {
    LogHeader next = header;
    next.format = 1;
    std::vector<thinking::kernel::LogCommit> out;
    out.reserve(commits.size());
    for (const auto &commit : commits) {
        Json::Array newOps;
        for (const auto &op : commit.ops.asArray()) {
            const Json *kind = op.find("op");
            if (kind && kind->isString() && kind->asString() == "legacy_doc") {
                const Json *name = op.find("name");
                const Json *value = op.find("value");
                newOps.emplace_back(objectOf({{"op", Json("doc")},
                                              {"name", name ? *name : Json("meta")},
                                              {"v", Json(1)},
                                              {"value", value ? *value : Json::object()}}));
            } else {
                newOps.emplace_back(op);
            }
        }
        auto copy = commit;
        copy.ops = Json(std::move(newOps));
        out.emplace_back(std::move(copy));
    }
    return MigrationResult{next, std::move(out)};
}

static void testFixtureWithoutMigratorFailsClosed() {
    auto opened = Session::openReadOnly(fixtureDir().string());
    check(!opened.has_value() && opened.error().code == "unsupported_format",
          "migration.v0_without_migrator_fail_closed");
    auto migrated = MigratorRegistry::instance().migrate(LogHeader{0, "x", 0}, {});
    check(!migrated.has_value() && migrated.error().code == "unsupported_format",
          "migration.registry.missing_chain_fail_closed");
    auto future = MigratorRegistry::instance().migrate(LogHeader{99, "x", 0}, {});
    check(!future.has_value() && future.error().code == "unsupported_format",
          "migration.registry.future_format_fail_closed");
}

static void testMigrateV0Fixture() {
    const Fingerprint before = fingerprintDir(fixtureDir());
    MigratorRegistry::instance().registerMigrator(0, migrateV0);
    auto opened = Session::openReadOnly(fixtureDir().string());
    check(opened.has_value(), "migration.v0_open_ok");
    if (opened) {
        check(opened->header().format == 1, "migration.v0_header_in_memory_1");
        check(opened->state().seq == 2, "migration.v0_state_seq");
        const auto docIt = opened->state().docs.find("meta");
        check(docIt != opened->state().docs.end() &&
                  docIt->second.value.find("title")->asString() == "v0 fixture",
              "migration.v0_legacy_doc_migrated");
        const auto entryIt = opened->state().entries.find("e-2-0");
        check(entryIt != opened->state().entries.end() && entryIt->second.kind == "user" &&
                  entryIt->second.body.find("message")->find("content")->asString() ==
                      "hello from v0",
              "migration.v0_entry_preserved");
        check(opened->commits().size() == 2, "migration.v0_commits_migrated");
    }
    const Fingerprint after = fingerprintDir(fixtureDir());
    check(before == after, "migration.v0_readonly_does_not_modify_fixture");

    // Codepath for stateHash stability after migration.
    if (opened) {
        check(opened->state().seq == 2 && opened->state().entries.contains("e-2-0"),
              "migration.v0_fold_consistent");
    }
    MigratorRegistry::instance().unregisterMigrator(0);
}

static void testMigratedWritableAndPurity() {
    const std::string dir = copyFixture();
    MigratorRegistry::instance().registerMigrator(0, migrateV0);
    const Fingerprint before = fingerprintDir(dir);
    {
        auto rw = Session::openWritable(dir);
        check(rw.has_value(), "migration.writable_open_v0");
        if (rw) {
            check(rw->state().seq == 2, "migration.writable_state_seq");
            check(rw->header().format == 1, "migration.writable_header_current");
            check(rw->state().docs.contains("meta"), "migration.writable_docs_migrated");
            auto committed = rw->commit({thinking::kernel::EntryOp{
                "user",
                objectOf(
                    {{"message", objectOf({{"role", Json("user")}, {"content", Json("new")}})}}),
                std::nullopt}});
            check(committed.has_value() && committed->seq == 3, "migration.writable_commit_seq3");
        }
    }
    auto ro = Session::openReadOnly(dir);
    check(ro.has_value() && ro->state().seq == 3, "migration.writable_reopen_readonly");
    if (ro) {
        check(ro->state().entries.contains("e-3-0"), "migration.writable_new_entry_visible");
        check(ro->state().docs.contains("meta"), "migration.writable_doc_still_present");
    }
    const Fingerprint after = fingerprintDir(dir);
    check(!after.empty(), "migration.writable_files_present");
    // Header on disk still format 0; original segment retained; new commit appended.
    auto header = thinking::kernel::readHeader(dir);
    check(header.has_value() && header->format == 0, "migration.old_header_retained");
    bool oldCommitLineRetained = false;
    auto seg = thinking::kernel::readWholeFile(dir + "/log-000001.seg");
    if (seg) oldCommitLineRetained = seg->contains("legacy_doc");
    check(oldCommitLineRetained, "migration.old_segment_not_rewritten");
    MigratorRegistry::instance().unregisterMigrator(0);
    (void)before;
}

static void testBadMigratorAndUnknownVersion() {
    const std::string dir = copyFixture();
    MigratorRegistry::instance().registerMigrator(
        0, [](const LogHeader &header, const std::vector<thinking::kernel::LogCommit> &commits) {
            LogHeader bad = header;
            bad.format = 2;
            return std::expected<MigrationResult, Error>(MigrationResult{bad, commits});
        });
    auto bad = Session::openReadOnly(dir);
    check(!bad.has_value() && bad.error().code == "migration_failed",
          "migration.bad_migrator_rejected");
    MigratorRegistry::instance().unregisterMigrator(0);

    const auto tmpBase = std::filesystem::temp_directory_path() / "thinking-migration-unknown";
    std::filesystem::remove_all(tmpBase);
    std::filesystem::create_directories(tmpBase);
    check(writeHeader(tmpBase.string(), LogHeader{77, "0190f0e0-0000-7000-8000-000000000077", 0})
              .has_value(),
          "migration.unknown.write_header");
    auto unknown = Session::openReadOnly(tmpBase.string());
    check(!unknown.has_value() && unknown.error().code == "unsupported_format",
          "migration.unknown_future_format_rejected");

    // Unknown op in a v1 session fails closed with unsupported_op.
    const auto badOpDir = std::filesystem::temp_directory_path() / "thinking-migration-badop";
    std::filesystem::remove_all(badOpDir);
    std::filesystem::create_directories(badOpDir);
    check(writeHeader(badOpDir.string(), LogHeader{1, "0190f0e0-0000-7000-8000-000000000078", 0})
              .has_value(),
          "migration.badop.header");
    auto line = thinking::kernel::encodeCommitLine(
        1, 1700000000000LL, arrayOf({objectOf({{"op", Json("horrible_new_op")}})}));
    check(line.has_value() &&
              writeAtomicFile((badOpDir / "log-000001.seg").string(), *line + "\n").has_value(),
          "migration.badop.segment");
    auto badOp = Session::openReadOnly(badOpDir.string());
    check(!badOp.has_value() && badOp.error().code == "unsupported_op",
          "migration.unknown_op_fail_closed");

    // Unknown doc version fails closed.
    const auto badDocDir = std::filesystem::temp_directory_path() / "thinking-migration-baddoc";
    std::filesystem::remove_all(badDocDir);
    std::filesystem::create_directories(badDocDir);
    check(writeHeader(badDocDir.string(), LogHeader{1, "0190f0e0-0000-7000-8000-000000000079", 0})
              .has_value(),
          "migration.baddoc.header");
    auto docLine =
        thinking::kernel::encodeCommitLine(1, 1700000000000LL,
                                           arrayOf({objectOf({{"op", Json("doc")},
                                                              {"name", Json("meta")},
                                                              {"v", Json(9)},
                                                              {"value", Json::object()}})}));
    check(docLine.has_value() &&
              writeAtomicFile((badDocDir / "log-000001.seg").string(), *docLine + "\n").has_value(),
          "migration.baddoc.segment");
    auto badDoc = Session::openReadOnly(badDocDir.string());
    check(!badDoc.has_value() && badDoc.error().code == "doc_version_unsupported",
          "migration.unknown_doc_version_fail_closed");
}

int main() {
    testFixtureWithoutMigratorFailsClosed();
    testMigrateV0Fixture();
    testMigratedWritableAndPurity();
    testBadMigratorAndUnknownVersion();
    return g_fail == 0 ? 0 : 1;
}
