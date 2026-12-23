#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "thinking/host.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::Session;
using thinking::kernel::SessionState;
using thinking::kernel::SessionStore;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::unique_ptr<Host> makeHost(const std::string &root) {
    std::filesystem::create_directories(root);
    const std::string emptyManifest = root + "/empty-manifest.json";
    const auto manifestWritten = thinking::kernel::writeAtomicFile(emptyManifest, "[]");
    check(manifestWritten.has_value(), "commands.setup.empty_manifest");
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = emptyManifest;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    check(host.has_value(), "commands.host_create");
    return host ? std::move(*host) : nullptr;
}

static std::string createSession(Host &host) {
    auto result = host.submit(CommandEnvelope{
        1, "createSession", objectOf({{"cwd", Json("/tmp")}, {"title", Json("Commands Test")}})});
    check(result.has_value(), "commands.setup.create_session");
    return result ? result->find("sessionId")->asString() : "";
}

static Json userBody(const std::string &text) {
    return objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
}

int main() {
    const auto root = std::filesystem::temp_directory_path() / "thinking-commands-test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    auto host = makeHost(root.string());
    if (!host) return 1;
    const std::string sessionId = createSession(*host);
    check(!sessionId.empty(), "commands.setup.session_id");

    // Fixture transcript: 3 entries in commit seq 2.
    {
        SessionStore store(root.string());
        auto session = store.openWritable(sessionId);
        check(session.has_value(), "commands.fixture.open");
        if (session) {
            EntryOp a;
            a.kind = "user";
            a.body = userBody("one");
            EntryOp b = a;
            b.body = userBody("two");
            EntryOp c = a;
            c.body = userBody("three");
            check(session->commit({Op{a}, Op{b}, Op{c}}).has_value(), "commands.fixture.entries");
        }
    }

    auto open = host->submit(
        CommandEnvelope{2, "openView",
                        objectOf({{"session", Json(sessionId)},
                                  {"window", objectOf({{"max", Json(2)}, {"min", Json(1)}})}})});
    check(open.has_value() && open->find("entries")->asArray().size() == 2 &&
              open->find("before")->asString() == "e-2-0",
          "commands.view.open_window");
    const std::string viewId = open ? open->find("viewId")->asString() : "";
    auto earlier = host->submit(CommandEnvelope{
        3, "loadEarlier",
        objectOf({{"view", Json(viewId)}, {"before", Json("e-2-0")}, {"count", Json(1)}})});
    check(earlier.has_value() && earlier->find("items")->asArray().size() == 1 &&
              earlier->find("items")->asArray()[0].find("id")->asString() == "e-2-0" &&
              earlier->find("before")->isNull(),
          "commands.view.load_earlier");
    auto gap = host->submit(CommandEnvelope{
        4, "fillGap",
        objectOf({{"view", Json(viewId)}, {"fromSeq", Json(2)}, {"toSeq", Json(2)}})});
    check(gap.has_value() && gap->find("items")->asArray().size() == 3, "commands.view.fill_gap");
    auto resumed = host->submit(
        CommandEnvelope{5, "resume", objectOf({{"view", Json(viewId)}, {"cursor", Json(1)}})});
    check(resumed.has_value() && resumed->find("cursor")->asInt() == 2 &&
              resumed->find("entries")->asArray().size() == 3,
          "commands.view.resume");
    auto closed = host->submit(CommandEnvelope{6, "closeView", objectOf({{"view", Json(viewId)}})});
    check(closed.has_value() && closed->find("ok")->asBool(), "commands.view.close");
    auto closedAgain = host->submit(CommandEnvelope{
        7, "loadEarlier", objectOf({{"view", Json(viewId)}, {"before", Json("e-2-0")}})});
    check(!closedAgain.has_value() && closedAgain.error().code == "view_not_found",
          "commands.view.closed_not_found");

    // Read-only session rejects writes.
    auto roView = host->submit(CommandEnvelope{
        8, "openView", objectOf({{"session", Json(sessionId)}, {"readOnly", Json(true)}})});
    check(roView.has_value(), "commands.readonly.open_view");
    auto roWrite = host->submit(CommandEnvelope{
        9, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("nope")}, {"mode", Json("prompt")}})});
    check(!roWrite.has_value() && roWrite.error().code == "read_only",
          "commands.readonly.send_input_rejected");
    auto roRename = host->submit(CommandEnvelope{
        10, "rename", objectOf({{"session", Json(sessionId)}, {"title", Json("x")}})});
    check(!roRename.has_value() && roRename.error().code == "read_only",
          "commands.readonly.rename_rejected");
    auto roViewId = roView ? roView->find("viewId")->asString() : "";
    check(host->submit(CommandEnvelope{11, "closeView", objectOf({{"view", Json(roViewId)}})})
              .has_value(),
          "commands.readonly.close");

    // Reset read-only marker by creating a second writable session for write commands.
    const std::string writableId = createSession(*host);
    auto sendInput = host->submit(CommandEnvelope{
        12, "sendInput",
        objectOf(
            {{"session", Json(writableId)}, {"text", Json("hello")}, {"mode", Json("prompt")}})});
    check(!sendInput.has_value() && sendInput.error().code == "no_generation_extension",
          "commands.send_input.no_generation_extension");
    {
        SessionStore store(root.string());
        auto read = store.openReadOnly(writableId);
        check(read.has_value() && read->state().docs.contains("inbox") &&
                  read->state().docs.at("inbox").value.asArray().size() == 1 &&
                  read->state().docs.at("inbox").value.asArray()[0].find("kind")->asString() ==
                      "prompt" &&
                  read->state().docs.at("inbox").value.asArray()[0].find("state")->asString() ==
                      "queued",
              "commands.send_input.inbox_doc_written");
    }

    auto approval = host->submit(CommandEnvelope{13, "approval",
                                                 objectOf({{"session", Json(writableId)},
                                                           {"key", Json("approval:abc")},
                                                           {"decision", Json("allow")}})});
    check(approval.has_value() && approval->find("ok")->asBool(), "commands.approval.ok");
    auto approvalAgain = host->submit(CommandEnvelope{14, "approval",
                                                      objectOf({{"session", Json(writableId)},
                                                                {"key", Json("approval:abc")},
                                                                {"decision", Json("deny")}})});
    check(approvalAgain.has_value() && approvalAgain->find("ok")->asBool(),
          "commands.approval.idempotent");
    auto model = host->submit(CommandEnvelope{15, "setModel",
                                              objectOf({{"session", Json(writableId)},
                                                        {"provider", Json("mock")},
                                                        {"model", Json("claude")}})});
    check(model.has_value(), "commands.set_model");
    auto effort = host->submit(CommandEnvelope{
        16, "setEffort", objectOf({{"session", Json(writableId)}, {"effort", Json("high")}})});
    check(effort.has_value(), "commands.set_effort");
    auto access = host->submit(
        CommandEnvelope{17, "setAccess",
                        objectOf({{"session", Json(writableId)},
                                  {"accessMode", Json("sandbox")},
                                  {"approvalMode", Json("ask")},
                                  {"writableRoots", thinking::kernel::arrayOf({Json("/tmp")})}})});
    check(access.has_value(), "commands.set_access");
    auto rename = host->submit(CommandEnvelope{
        18, "rename", objectOf({{"session", Json(writableId)}, {"title", Json("Renamed")}})});
    check(rename.has_value(), "commands.rename");
    auto compact =
        host->submit(CommandEnvelope{19, "compact", objectOf({{"session", Json(writableId)}})});
    check(compact.has_value() && compact->find("taskId")->isString(), "commands.compact");
    const std::string taskId = compact ? compact->find("taskId")->asString() : "";
    auto abort =
        host->submit(CommandEnvelope{20, "abort", objectOf({{"session", Json(writableId)}})});
    check(abort.has_value() && abort->find("aborted")->asBool(), "commands.abort");
    {
        SessionStore store(root.string());
        auto read = store.openReadOnly(writableId);
        const SessionState &state = read->state();
        check(state.docs.at("approvals").value.find("approval:abc") != nullptr &&
                  state.docs.at("approvals")
                          .value.find("approval:abc")
                          ->find("decision")
                          ->asString() == "allow" &&
                  state.signals.contains("approval:abc") &&
                  state.signals.at("approval:abc").value.find("decision")->asString() == "allow",
              "commands.approval.doc_and_signal");
        check(state.docs.at("agent").value.find("model")->asString() == "claude" &&
                  state.docs.at("agent").value.find("provider")->asString() == "mock" &&
                  state.docs.at("agent").value.find("effort")->asString() == "high",
              "commands.agent_doc_updated");
        check(state.docs.at("meta").value.find("accessMode")->asString() == "sandbox" &&
                  state.docs.at("meta").value.find("approvalMode")->asString() == "ask" &&
                  state.docs.at("meta").value.find("title")->asString() == "Renamed",
              "commands.meta_doc_updated");
        check(state.tasks.contains(taskId) && state.tasks.at(taskId).status == "failed" &&
                  state.tasks.at(taskId).name == "compact",
              "commands.compact_aborted");
    }

    // View events after write command.
    auto viewWritable =
        host->submit(CommandEnvelope{21, "openView", objectOf({{"session", Json(writableId)}})});
    check(viewWritable.has_value(), "commands.events.open_view");
    for (;;) {
        auto drained = host->poll(32, 0);
        if (!drained || drained->empty()) break;
    }
    auto renamed = host->submit(CommandEnvelope{
        22, "rename", objectOf({{"session", Json(writableId)}, {"title", Json("Renamed2")}})});
    check(renamed.has_value(), "commands.events.rename");
    auto events = host->poll(32, 0);
    bool sawViewCommit = false, sawWake = false;
    if (events) {
        for (const auto &event : *events) {
            if (event.find("type") && event.find("type")->asString() == "view.commit" &&
                event.find("view")->asString() == viewWritable->find("viewId")->asString()) {
                sawViewCommit = true;
            }
            if (event.find("type") && event.find("type")->asString() == "wake" &&
                event.find("session")->asString() == writableId) {
                sawWake = true;
            }
        }
    }
    check(sawViewCommit && sawWake, "commands.events.view_commit_and_wake");

    auto invoke = host->submit(CommandEnvelope{
        23, "invoke", objectOf({{"session", Json(writableId)}, {"command", Json("login")}})});
    check(!invoke.has_value() && invoke.error().code == "unknown_command",
          "commands.invoke.unknown_handler");
    auto forkCmd =
        host->submit(CommandEnvelope{24, "fork", objectOf({{"session", Json(writableId)}})});
    check(forkCmd.has_value() && forkCmd->find("sessionId") != nullptr &&
              forkCmd->find("sessionId")->isString() &&
              forkCmd->find("sessionId")->asString() != writableId,
          "commands.fork.ok");
    auto missing = host->submit(
        CommandEnvelope{25, "openView", objectOf({{"session", Json("missing-session")}})});
    check(!missing.has_value() && missing.error().code == "not_found",
          "commands.open_view.missing_session");
    auto badApproval = host->submit(CommandEnvelope{26, "approval", Json::object()});
    check(!badApproval.has_value() && badApproval.error().code == "invalid_args",
          "commands.approval.invalid_args");
    auto unknownCmd = host->submit(CommandEnvelope{27, "whatIsThis", Json::object()});
    check(!unknownCmd.has_value() && unknownCmd.error().code == "unknown_command",
          "commands.unknown");
    auto shutdownResult = host->shutdown();
    check(shutdownResult.has_value(), "commands.shutdown");
    std::filesystem::remove_all(root);
    return g_fail == 0 ? 0 : 1;
}
