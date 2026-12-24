#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "kernel/commit/builder.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/format.h"
#include "kernel/log/open.h"
#include "kernel/log/reader.h"
#include "kernel/log/writer.h"
#include "kernel/state/fold.h"

using thinking::kernel::canonicalState;
using thinking::kernel::CommitBuilder;
using thinking::kernel::createSessionDir;
using thinking::kernel::fold;
using thinking::kernel::Json;
using thinking::kernel::LogHeader;
using thinking::kernel::LogReader;
using thinking::kernel::LogWriter;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::readWholeFile;
using thinking::kernel::Session;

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

static void childRun(const std::string &dir, const std::string &point) {
    setenv("THINKING_CHAOS_KILL_AT", point.c_str(), 1);
    auto writer = LogWriter::open(dir);
    if (!writer) ::_exit(2);
    auto initial = fold((*writer)->existingCommits());
    if (!initial) ::_exit(3);
    CommitBuilder builder(**writer, *initial, [] { return 1700000000000LL; });
    auto result = builder.commit({entryOp("child-" + point)});
    ::_exit(result ? 0 : 4);
}

static void testCommitBoundaries() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-chaos-commit";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string dir = base.string();
    check(createSessionDir(dir, LogHeader{1, "0190f0e0-0000-7000-8000-000000000021", 1700000000000})
              .has_value(),
          "chaos.session.create");
    {
        auto writer = LogWriter::open(dir);
        check(writer.has_value(), "chaos.initial.writer");
        if (writer) {
            CommitBuilder builder(**writer, thinking::kernel::SessionState{},
                                  [] { return 1700000000000LL; });
            check(builder.commit({entryOp("initial")}).has_value(), "chaos.initial.commit");
            (**writer).close();
        }
    }

    const std::vector<std::string> points = {
        "before_commit", "before_write", "write_half", "after_write_before_fsync",
        "after_fsync",   "after_commit",
    };
    for (const std::string &point : points) {
        auto beforeRead = Session::openReadOnly(dir);
        check(beforeRead.has_value(), "chaos.before_readonly");
        const std::uint64_t seqBefore = beforeRead ? beforeRead->state().seq : 0;

        const pid_t pid = ::fork();
        check(pid >= 0, "chaos.fork");
        if (pid == 0) {
            childRun(dir, point);
        }
        int status = 0;
        const pid_t waited = ::waitpid(pid, &status, 0);
        check(waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 137,
              "chaos.child_killed_137");

        auto ro = Session::openReadOnly(dir);
        check(ro.has_value(), "chaos.readonly_after_kill");
        bool seqValid = false;
        if (ro) {
            seqValid = (ro->state().seq == seqBefore || ro->state().seq == seqBefore + 1);
            check(seqValid, "chaos.state_is_prefix_or_next");
            const auto lines = ro->commits().size();
            check(lines == ro->state().seq, "chaos.log_seq_lines_contiguous");
            // Files must end with newline for every surviving commit.
            const auto segPath = std::filesystem::path(dir) / "commits-000001.log";
            auto content = readWholeFile(segPath.string());
            if (point == "write_half") {
                check(ro && ro->truncated() && content && !content->empty() &&
                          content->back() != '\n',
                      "chaos.readonly_surviving_file_clean");
            } else {
                check(content.has_value() && !content->empty() && content->back() == '\n',
                      "chaos.readonly_surviving_file_clean");
            }
        }

        // Writable recovery truncates torn tail and continues with contiguous seq.
        std::uint64_t recoveredSeq = 0;
        {
            auto rw = Session::openWritable(dir);
            check(rw.has_value(), "chaos.writable_recover");
            if (rw) {
                recoveredSeq = rw->state().seq;
                check(ro && canonicalState(rw->state()) == canonicalState(ro->state()),
                      "chaos.readonly_writable_state_equal");
                auto committed = rw->commit({entryOp("recovery-" + point)});
                check(committed.has_value() && committed->seq == recoveredSeq + 1,
                      "chaos.recovery_commit_next_seq");
            }
        }
        auto finalRead = Session::openReadOnly(dir);
        check(finalRead.has_value() && finalRead->state().seq == recoveredSeq + 1,
              "chaos.final_state_seq");
        if (finalRead) {
            check(
                finalRead->state().entries.contains("e-" + std::to_string(recoveredSeq + 1) + "-0"),
                "chaos.recovery_entry_derived_id");
        }
    }

    // Log is still fully valid after all crash boundaries; every line parses.
    auto finalReader = LogReader::openReadOnly(dir);
    check(finalReader.has_value() && finalReader->commits().size() == finalReader->tailSeq(),
          "chaos.final_log_valid");
    auto finalSession = Session::openReadOnly(dir);
    if (finalReader) {
        auto finalFold = fold(finalReader->commits());
        check(finalFold.has_value() && finalSession.has_value() &&
                  canonicalState(*finalFold) == canonicalState(finalSession->state()),
              "chaos.final_fold_matches_open");
    }
}

int main() {
    testCommitBoundaries();
    return g_fail == 0 ? 0 : 1;
}
