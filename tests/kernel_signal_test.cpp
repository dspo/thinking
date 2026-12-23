#include <cstdio>
#include <string>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "kernel/signal/approval_key.h"
#include "kernel/signal/sha256.h"
#include "kernel/signal/signals.h"
#include "kernel/state/apply.h"

using thinking::kernel::applyCommit;
using thinking::kernel::approvalDigest;
using thinking::kernel::ApprovalDigestInput;
using thinking::kernel::approvalKey;
using thinking::kernel::findSignal;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::SessionState;
using thinking::kernel::sha256Hex;
using thinking::kernel::SignalOp;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;
using thinking::kernel::waitingSatisfied;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static void testSha256Vectors() {
    check(sha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "signal.sha256.empty");
    check(sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "signal.sha256.abc");
    check(sha256Hex("The quick brown fox jumps over the lazy dog") ==
              "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592",
          "signal.sha256.fox");
}

static void testSignalLatestWins() {
    SessionState state;
    SignalOp signal;
    signal.key = "approval:abc";
    signal.name = "approval";
    signal.version = 1;
    signal.value = objectOf({{"decision", Json("allow")}});
    check(applyCommit(&state, 1, {Op{signal}}).has_value(), "signal.apply.first");
    check(findSignal(state, "approval:abc") != nullptr &&
              findSignal(state, "approval:abc")->value.find("decision")->asString() == "allow",
          "signal.first_value_visible");
    signal.value = objectOf({{"decision", Json("deny")}});
    check(applyCommit(&state, 2, {Op{signal}}).has_value(), "signal.apply.overwrite");
    check(findSignal(state, "approval:abc")->value.find("decision")->asString() == "deny",
          "signal.latest_wins");
    check(findSignal(state, "approval:abc")->seq == 2, "signal.seq_updated");
    SignalOp other{"other:key", "other", 1, Json(3)};
    check(applyCommit(&state, 3, {Op{other}}).has_value(), "signal.apply.second_key");
    check(findSignal(state, "other:key") != nullptr && findSignal(state, "missing") == nullptr,
          "signal.find_keys");
}

static void testWaitingSatisfaction() {
    SessionState state;
    SignalOp signal{"go", "go-signal", 1, Json(true)};
    check(applyCommit(&state, 1, {Op{signal}}).has_value(), "signal.wait.setup_signal");
    TaskOp create;
    create.type = "create";
    create.id = taskId(2, 0);
    create.name = "generation";
    create.version = "1.0.0";
    create.phase = "run";
    const std::string pendingTask = create.id;
    check(applyCommit(&state, 2, {Op{create}}).has_value(), "signal.wait.setup_task");
    TaskOp start;
    start.type = "start";
    start.id = pendingTask;
    check(applyCommit(&state, 3, {Op{start}}).has_value(), "signal.wait.setup_start");
    TaskOp done;
    done.type = "done";
    done.id = pendingTask;
    check(applyCommit(&state, 4, {Op{done}}).has_value(), "signal.wait.setup_done");

    check(waitingSatisfied(state, {"signal:go"}), "signal.wait.prewritten_signal");
    check(!waitingSatisfied(state, {"signal:missing"}), "signal.wait.missing_signal");
    check(waitingSatisfied(state, {"task:" + pendingTask}), "signal.wait.task_done");
    check(!waitingSatisfied(state, {"task:t-9-0"}), "signal.wait.missing_task");
    check(!waitingSatisfied(state, {"session:child-session"}), "signal.wait.session_no_callback");
    bool terminal = false;
    auto callback = [&terminal](std::string_view id) { return terminal && id == "child-session"; };
    check(!waitingSatisfied(state, {"session:child-session"}, callback),
          "signal.wait.session_false");
    terminal = true;
    check(waitingSatisfied(state, {"session:child-session"}, callback), "signal.wait.session_true");
    check(!waitingSatisfied(state, {"session:other-session"}, callback),
          "signal.wait.session_wrong_id");
    check(waitingSatisfied(state, {"signal:go", "task:" + pendingTask, "session:child-session"},
                           callback),
          "signal.wait.all_tokens_required_met");
    check(!waitingSatisfied(state, {"signal:go", "signal:missing"}, callback),
          "signal.wait.one_missing_fails");
    check(!waitingSatisfied(state, {}, callback), "signal.wait.empty_false");
    check(!waitingSatisfied(state, {"bogus:x"}, callback), "signal.wait.bad_token_false");

    // failed task satisfies task wait token as well.
    TaskOp create2;
    create2.type = "create";
    create2.id = taskId(5, 0);
    create2.name = "generation";
    create2.version = "1.0.0";
    create2.phase = "run";
    const std::string failedTask = create2.id;
    check(applyCommit(&state, 5, {Op{create2}}).has_value(), "signal.wait.failed_task_setup");
    TaskOp fail;
    fail.type = "fail";
    fail.id = failedTask;
    fail.error = "aborted";
    fail.errorKind = "aborted";
    check(applyCommit(&state, 6, {Op{fail}}).has_value(), "signal.wait.failed_task_fail");
    check(waitingSatisfied(state, {"task:" + failedTask}), "signal.wait.task_failed");
}

static void testApprovalKeys() {
    ApprovalDigestInput bash;
    bash.tool = "Bash";
    bash.args = objectOf({{"command", Json("ls")}});
    check(approvalDigest(bash) == "28d87c67fbac8755b60b4fcd4ebe6bcf",
          "signal.approval.bash_digest");
    check(approvalKey(bash) == "approval:28d87c67fbac8755b60b4fcd4ebe6bcf",
          "signal.approval.bash_key");

    ApprovalDigestInput write;
    write.tool = "Write";
    write.args = objectOf({{"path", Json("/tmp/a")}, {"content", Json("hi")}});
    write.paths = {"/tmp/a"};
    check(approvalDigest(write) == "f8a84e1422c74452d7711d8a821e7497",
          "signal.approval.write_digest");
    check(approvalKey(write) == "approval:f8a84e1422c74452d7711d8a821e7497",
          "signal.approval.write_key");

    ApprovalDigestInput sorted;
    sorted.tool = "Write";
    sorted.args = objectOf({{"path", Json("/tmp/a")}, {"content", Json("hi")}});
    sorted.paths = {"/tmp/a", "/tmp/b"};
    ApprovalDigestInput unsorted = sorted;
    unsorted.paths = {"/tmp/b", "/tmp/a"};
    check(approvalDigest(unsorted) == approvalDigest(sorted), "signal.approval.paths_sorted");
    ApprovalDigestInput onePath = sorted;
    onePath.paths = {"/tmp/a"};
    check(approvalDigest(onePath) != approvalDigest(sorted), "signal.approval.paths_affect_digest");
    ApprovalDigestInput differentArgs = write;
    differentArgs.args = objectOf({{"path", Json("/tmp/b")}, {"content", Json("hi")}});
    check(approvalDigest(differentArgs) != approvalDigest(write),
          "signal.approval.args_affect_digest");
    check(approvalDigest(write).size() == 32, "signal.approval.digest_length");
}

int main() {
    testSha256Vectors();
    testSignalLatestWins();
    testWaitingSatisfaction();
    testApprovalKeys();
    return g_fail == 0 ? 0 : 1;
}
