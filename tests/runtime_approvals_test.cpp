#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/signal/sha256.h"
#include "support/timeout.h"
#include "thinking/host.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::DocOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::SessionStore;
using thinking::kernel::sha256Hex;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string sseEvent(const std::string &event, const std::string &data) {
    return "event: " + event + "\ndata: " + data + "\n\n";
}

static std::string textStream(const std::string &text) {
    return sseEvent(
               "message_start",
               R"({"type":"message_start","message":{"id":"msg_text","model":"mock-model","usage":{"input_tokens":5,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
           sseEvent(
               "content_block_start",
               R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})") +
           sseEvent(
               "content_block_delta",
               std::string(
                   R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":")") +
                   text + R"("}})") +
           sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
           sseEvent(
               "message_delta",
               R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":2}})") +
           sseEvent("message_stop", R"({"type":"message_stop"})");
}

static std::string escapeJsonString(const std::string &text) {
    std::string out;
    for (const char c : text) {
        if (c == '\\' || c == '"') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

static std::string toolUseStream(const std::string &callId, const std::string &name,
                                 const std::string &path) {
    const std::string partial = R"({"path":")" + path + R"("})";
    const std::size_t split = partial.size() / 2;
    const std::string first = partial.substr(0, split);
    const std::string second = partial.substr(split);
    return sseEvent(
               "message_start",
               R"({"type":"message_start","message":{"id":"msg_tool","model":"mock-model","usage":{"input_tokens":6,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
           sseEvent(
               "content_block_start",
               std::string(
                   R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":")") +
                   callId + R"(","name":")" + name + R"(","input":{}}})") +
           sseEvent(
               "content_block_delta",
               std::string(
                   R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":")") +
                   escapeJsonString(first) + R"("}})") +
           sseEvent(
               "content_block_delta",
               std::string(
                   R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":")") +
                   escapeJsonString(second) + R"("}})") +
           sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
           sseEvent(
               "message_delta",
               R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":3}})") +
           sseEvent("message_stop", R"({"type":"message_stop"})");
}

class MockSseServer {
public:
    MockSseServer() : listenFd(::socket(AF_INET, SOCK_STREAM, 0)) {
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
              "approvals.mock.bind");
        ::listen(listenFd, 16);
        socklen_t len = sizeof(addr);
        ::getsockname(listenFd, reinterpret_cast<sockaddr *>(&addr), &len);
        port = ntohs(addr.sin_port);
        thread = std::thread([this] { acceptLoop(); });
    }

    ~MockSseServer() {
        stop.store(true);
        if (listenFd >= 0) ::close(listenFd);
        if (thread.joinable()) thread.join();
        std::vector<std::thread> toJoin;
        {
            std::scoped_lock lock(clientsMutex);
            toJoin.swap(clients);
        }
        for (auto &client : toJoin) {
            if (client.joinable()) client.join();
        }
    }

    std::string url(const std::string &path) const {
        return "http://127.0.0.1:" + std::to_string(port) + path;
    }

    std::string lastBody(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = bodies.find(path);
        return it == bodies.end() ? "" : it->second;
    }

    int hits(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = hitsMap.find(path);
        return it == hitsMap.end() ? 0 : it->second;
    }

private:
    static void sendAll(int fd, const std::string &data) {
        std::size_t sent = 0;
        while (sent < data.size()) {
            const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
            if (n <= 0) return;
            sent += static_cast<std::size_t>(n);
        }
    }

    void acceptLoop() {
        while (!stop.load()) {
            pollfd pfd{listenFd, POLLIN, 0};
            if (::poll(&pfd, 1, 20) <= 0) continue;
            const int fd = ::accept(listenFd, nullptr, nullptr);
            if (fd < 0) continue;
            std::scoped_lock lock(clientsMutex);
            clients.emplace_back([this, fd] {
                handleConnection(fd);
                ::close(fd);
            });
        }
    }

    static std::string toolInfo(const std::string &path) {
        if (path == "/v1/read") return "MockRead|/a|read complete";
        if (path == "/v1/write") return "MockWrite|/b|write complete";
        if (path == "/v1/deny") return "MockWrite|/c|deny handled";
        if (path == "/v1/auto") return "MockWrite|/d|auto complete";
        return "MockRead|/z|done";
    }

    void handleConnection(int fd) {
        std::string buffer;
        char chunk[4096];
        while (!buffer.contains("\r\n\r\n")) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) return;
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        const std::size_t headerEnd = buffer.find("\r\n\r\n") + 4;
        const std::size_t sp1 = buffer.find(' ');
        const std::size_t sp2 =
            sp1 == std::string::npos ? std::string::npos : buffer.find(' ', sp1 + 1);
        const std::string path = sp1 == std::string::npos || sp2 == std::string::npos
                                     ? "/"
                                     : buffer.substr(sp1 + 1, sp2 - sp1 - 1);
        std::size_t contentLength = 0;
        std::string lower = buffer.substr(0, headerEnd);
        for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const std::size_t clPos = lower.find("content-length:");
        if (clPos != std::string::npos) {
            contentLength = static_cast<std::size_t>(std::stoull(buffer.substr(clPos + 15)));
        }
        while (buffer.size() < headerEnd + contentLength) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        const std::string body =
            buffer.size() >= headerEnd ? buffer.substr(headerEnd, contentLength) : "";
        int hit = 0;
        {
            std::scoped_lock lock(mutex);
            hit = ++hitsMap[path];
            bodies[path] = body;
        }
        sendAll(fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
        std::string stream;
        if (path.starts_with("/v1/")) {
            const std::string info = toolInfo(path);
            const std::size_t p1 = info.find('|');
            const std::size_t p2 = info.find('|', p1 + 1);
            const std::string toolName = info.substr(0, p1);
            const std::string toolPath = info.substr(p1 + 1, p2 - p1 - 1);
            const std::string finalText = info.substr(p2 + 1);
            if (hit % 2 == 1) {
                const std::string callId = toolName == "MockRead" ? "call_read_1" : "call_write_1";
                stream = toolUseStream(callId, toolName, toolPath);
            } else {
                stream = textStream(finalText);
            }
        } else {
            stream = textStream("unexpected");
        }
        for (std::size_t pos = 0; pos < stream.size(); pos += 37) {
            sendAll(fd, stream.substr(pos, 37));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::mutex mutex;
    std::map<std::string, int> hitsMap;
    std::map<std::string, std::string> bodies;
};

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

static const char *kMockToolsBundle = R"JS(
var __thinkingExtension = { default: {
  name: "mocktools",
  version: "1.0.0",
  tools: [
    { name: "MockRead", description: "Mock read.", parameters: { type: "object" },
      replay: { class: "pure" }, requires: [], readOnly: true,
      execute: function (args) { return { output: "read:" + String((args && args.path) || "") }; } },
    { name: "MockWrite", description: "Mock write.", parameters: { type: "object" },
      replay: { class: "atMostOnce" }, requires: [], requiresApproval: true,
      execute: function (args) { return { output: "wrote:" + String((args && args.path) || "") }; } }
  ]
} };
)JS";

static std::string writeMockExtension(const std::filesystem::path &base) {
    const auto dist = base / "dist";
    std::filesystem::create_directories(dist);
    const std::string source = kMockToolsBundle;
    const auto written =
        thinking::kernel::writeAtomicFile((dist / "mocktools-1.0.0.js").string(), source);
    check(written.has_value(), "approvals.setup.write_bundle");
    const std::string manifest = thinking::kernel::canonical(
        Json(Json::Array{objectOf({{"name", Json("mocktools")},
                                   {"version", Json("1.0.0")},
                                   {"sha256", Json(sha256Hex(source))},
                                   {"file", Json("mocktools-1.0.0.js")}})}));
    const auto writtenManifest =
        thinking::kernel::writeAtomicFile((dist / "manifest.json").string(), manifest);
    check(writtenManifest.has_value(), "approvals.setup.write_manifest");
    return base.string();
}

static std::unique_ptr<Host> makeHost(const std::string &root, const std::string &extDir) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    options.extensionsDir = extDir;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    check(host.has_value(), "approvals.host_create");
    if (host) {
        auto applied =
            (*host)->submit(CommandEnvelope{1, "applyRegistry",
                                            objectOf({{"builtinsBundlePath", Json(manifestPath())},
                                                      {"extensionsDir", Json(extDir)}})});
        check(applied.has_value(), "approvals.apply_registry");
    }
    return host ? std::move(*host) : nullptr;
}

static std::string setupSession(const std::string &root, const std::string &extDir,
                                const std::string &url, const std::string &approvalMode) {
    auto host = makeHost(root, extDir);
    if (!host) return "";
    auto created = host->submit(CommandEnvelope{1, "createSession",
                                                objectOf({{"cwd", Json(root)},
                                                          {"title", Json("Approval Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")},
                                                          {"approvalMode", Json(approvalMode)}})});
    if (!created) {
        check(false, "approvals.create_session");
        return "";
    }
    const std::string sessionId = created->find("sessionId")->asString();
    auto shutdown = host->shutdown();
    check(shutdown.has_value(), "approvals.setup_shutdown");
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    check(session.has_value(), "approvals.setup_open");
    if (session) {
        auto committed = session->commit(
            {Op{DocOp{"x.generation.llm", 1,
                      objectOf({{"url", Json(url)}, {"wire", Json("anthropic-messages")}})}}});
        check(committed.has_value(), "approvals.setup_write_llm_config");
    }
    return sessionId;
}

static bool isLiveEvent(const Json &event, bool idle) {
    if (!event.isObject() || event.find("type") == nullptr ||
        event.find("type")->asString() != "view.commit") {
        return false;
    }
    const Json *docs = event.find("docs");
    if (docs == nullptr || !docs->isArray()) return false;
    return std::ranges::any_of(docs->asArray(), [idle](const Json &change) {
        if (!change.isObject() || change.find("name") == nullptr ||
            !change.find("name")->isString() || change.find("name")->asString() != "live") {
            return false;
        }
        const Json *value = change.find("value");
        if (value == nullptr || !value->isObject()) return false;
        if (idle) {
            return value->find("status") != nullptr &&
                   value->find("status")->asString() == "idle" &&
                   (value->find("runId") == nullptr || value->find("runId")->isNull());
        }
        return value->find("pendingGate") != nullptr && value->find("pendingGate")->isObject();
    });
}

static bool pollUntil(Host &host, bool idle, std::chrono::milliseconds timeout,
                      Json *lastEvent = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 20);
        if (!events) return false;
        for (const auto &event : *events) {
            if (isLiveEvent(event, idle)) {
                if (lastEvent != nullptr) *lastEvent = event;
                return true;
            }
        }
    }
    return false;
}

static std::vector<Json> entriesByKind(const thinking::kernel::SessionState &state,
                                       const std::string &kind) {
    std::vector<Json> out;
    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it != state.entries.end() && it->second.kind == kind) out.push_back(it->second.body);
    }
    return out;
}

static Json docOf(const thinking::kernel::SessionState &state, const std::string &name) {
    const auto it = state.docs.find(name);
    return it == state.docs.end() ? Json(nullptr) : it->second.value;
}

static Json pendingGateFromEvent(const Json &event) {
    const Json *docs = event.find("docs");
    if (docs == nullptr || !docs->isArray()) return Json(nullptr);
    for (const auto &change : docs->asArray()) {
        if (change.find("name") != nullptr && change.find("name")->isString() &&
            change.find("name")->asString() == "live") {
            const Json *value = change.find("value");
            if (value != nullptr && value->isObject() && value->find("pendingGate") != nullptr) {
                return *value->find("pendingGate");
            }
        }
    }
    return Json(nullptr);
}

static bool hasApprovalResolvedEntry(const thinking::kernel::SessionState &state,
                                     const std::string &key, const std::string &decision) {
    const auto customs = entriesByKind(state, "custom");
    return std::ranges::any_of(customs, [&key, &decision](const Json &entry) {
        if (entry.find("customType") == nullptr ||
            entry.find("customType")->asString() != "event:approval_resolved") {
            return false;
        }
        const Json *data = entry.find("data");
        return data != nullptr && data->isObject() && data->find("key") != nullptr &&
               data->find("key")->asString() == key && data->find("decision") != nullptr &&
               data->find("decision")->asString() == decision;
    });
}

static void testReadOnlyAskAutoAllows(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-approvals-read";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string extDir = writeMockExtension(base / "mockext");
    const std::string sessionId = setupSession(root, extDir, server.url("/v1/read"), "ask");
    if (sessionId.empty()) return;
    auto host = makeHost(root, extDir);
    if (!host) return;
    auto view =
        host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})});
    check(view.has_value(), "approvals.read_open_view");
    auto input = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("read")}, {"mode", Json("prompt")}})});
    check(input.has_value() && input->find("queued")->asBool(), "approvals.read_send_input");
    check(pollUntil(*host, true, thinking::test::scaledTimeout(5000)), "approvals.read_idle");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    check(ro.has_value(), "approvals.read_reopen");
    if (ro) {
        const auto &state = ro->state();
        const auto toolResults = entriesByKind(state, "tool_result");
        check(toolResults.size() == 1 &&
                  toolResults[0].find("toolUseId")->asString() == "call_read_1" &&
                  toolResults[0].find("name")->asString() == "MockRead" &&
                  toolResults[0].find("content")->asString() == "read:/a" &&
                  !toolResults[0].find("isError")->asBool(),
              "approvals.read_only_no_gate_result");
        const auto assistants = entriesByKind(state, "assistant");
        check(assistants.size() == 2, "approvals.read_two_assistant_entries");
        const Json approvals = docOf(state, "approvals");
        check(approvals.isNull() || (approvals.isObject() && approvals.asObject().empty()),
              "approvals.read_no_approval_entries");
        const std::string secondBody = server.lastBody("/v1/read");
        check(secondBody.contains("tool_result") && secondBody.contains("call_read_1") &&
                  secondBody.contains("read:/a"),
              "approvals.read_second_request_has_tool_result");
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("pendingGate") == nullptr,
              "approvals.read_live_idle_no_gate");
    }
    check(host->shutdown().has_value(), "approvals.read_shutdown");
    std::filesystem::remove_all(base);
}

static void testWriteAskAllowAcrossRestart(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-approvals-allow";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string extDir = writeMockExtension(base / "mockext");
    const std::string sessionId = setupSession(root, extDir, server.url("/v1/write"), "ask");
    if (sessionId.empty()) return;
    std::string key;
    {
        auto host = makeHost(root, extDir);
        if (!host) return;
        auto view =
            host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})});
        check(view.has_value(), "approvals.allow_open_view");
        auto input = host->submit(CommandEnvelope{3, "sendInput",
                                                  objectOf({{"session", Json(sessionId)},
                                                            {"text", Json("write")},
                                                            {"mode", Json("prompt")}})});
        check(input.has_value(), "approvals.allow_send_input");
        Json gateEvent;
        check(pollUntil(*host, false, thinking::test::scaledTimeout(5000), &gateEvent),
              "approvals.allow_pending_gate_committed");
        const Json gate = pendingGateFromEvent(gateEvent);
        key = gate.isObject() && gate.find("key") != nullptr ? gate.find("key")->asString() : "";
        check(!key.empty() && key.starts_with("approval:"), "approvals.allow_gate_key_prefix");
        const bool gateShape =
            gate.isObject() && gate.find("tool") != nullptr && gate.find("tool")->isString() &&
            gate.find("tool")->asString() == "MockWrite" && gate.find("args") != nullptr &&
            gate.find("args")->isObject() && gate.find("args")->find("path") != nullptr &&
            gate.find("args")->find("path")->asString() == "/b";
        check(gateShape, "approvals.allow_gate_tool_args");
        check(host->shutdown().has_value(), "approvals.allow_shutdown_waiting");
    }
    {
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        check(ro.has_value(), "approvals.allow_waiting_state_reopen");
        if (ro) {
            const Json live = docOf(ro->state(), "live");
            check(live.isObject() && live.find("pendingGate") != nullptr &&
                      live.find("pendingGate")->find("key")->asString() == key,
                  "approvals.allow_waiting_pending_gate_on_disk");
            bool sawWaitingTool = false;
            bool sawWaitingTask = false;
            if (live.find("tools") != nullptr && live.find("tools")->isArray()) {
                for (const auto &tool : live.find("tools")->asArray()) {
                    if (tool.find("callId") != nullptr &&
                        tool.find("callId")->asString() == "call_write_1" &&
                        tool.find("status")->asString() == "waiting") {
                        sawWaitingTool = true;
                    }
                }
            }
            for (const auto &[id, task] : ro->state().tasks) {
                (void)id;
                if (task.name == "tool" && task.status == "waiting") sawWaitingTask = true;
            }
            check(sawWaitingTool, "approvals.allow_live_tools_waiting");
            check(sawWaitingTask, "approvals.allow_tool_task_waiting");
        }
    }
    auto host = makeHost(root, extDir);
    if (!host) return;
    auto view =
        host->submit(CommandEnvelope{4, "openView", objectOf({{"session", Json(sessionId)}})});
    check(view.has_value(), "approvals.allow_restart_open_view");
    auto approved = host->submit(CommandEnvelope{
        5, "approval",
        objectOf({{"session", Json(sessionId)}, {"key", Json(key)}, {"decision", Json("allow")}})});
    check(approved.has_value() && approved->find("ok")->asBool(), "approvals.allow_command");
    check(pollUntil(*host, true, thinking::test::scaledTimeout(5000)),
          "approvals.allow_resumes_and_finishes");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        const auto toolResults = entriesByKind(state, "tool_result");
        check(toolResults.size() == 1 && toolResults[0].find("content")->asString() == "wrote:/b" &&
                  !toolResults[0].find("isError")->asBool(),
              "approvals.allow_tool_result_written");
        const auto assistants = entriesByKind(state, "assistant");
        check(assistants.size() == 2 && assistants[1]
                                                .find("message")
                                                ->find("content")
                                                ->asArray()[0]
                                                .find("text")
                                                ->asString() == "write complete",
              "approvals.allow_final_assistant");
        const Json approvals = docOf(state, "approvals");
        check(approvals.isObject() && approvals.find(key) != nullptr &&
                  approvals.find(key)->find("decision")->asString() == "allow",
              "approvals.allow_doc_recorded");
        check(hasApprovalResolvedEntry(state, key, "allow"), "approvals.allow_event_entry");
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("pendingGate") == nullptr &&
                  live.find("tools")->asArray()[0].find("status")->asString() == "done",
              "approvals.allow_live_cleared_done");
        bool allTasksTerminal = true;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.status != "done") allTasksTerminal = false;
        }
        check(allTasksTerminal, "approvals.allow_all_tasks_done");
    }
    check(host->shutdown().has_value(), "approvals.allow_shutdown");
    std::filesystem::remove_all(base);
}

static void testWriteAskDeny(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-approvals-deny";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string extDir = writeMockExtension(base / "mockext");
    const std::string sessionId = setupSession(root, extDir, server.url("/v1/deny"), "ask");
    if (sessionId.empty()) return;
    auto host = makeHost(root, extDir);
    if (!host) return;
    auto view =
        host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})});
    check(view.has_value(), "approvals.deny_open_view");
    auto input = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("deny")}, {"mode", Json("prompt")}})});
    check(input.has_value(), "approvals.deny_send_input");
    Json gateEvent;
    check(pollUntil(*host, false, thinking::test::scaledTimeout(5000), &gateEvent),
          "approvals.deny_pending_gate");
    const Json gate = pendingGateFromEvent(gateEvent);
    const std::string key =
        gate.isObject() && gate.find("key") != nullptr ? gate.find("key")->asString() : "";
    check(!key.empty(), "approvals.deny_gate_key");
    auto denied = host->submit(CommandEnvelope{
        4, "approval",
        objectOf({{"session", Json(sessionId)}, {"key", Json(key)}, {"decision", Json("deny")}})});
    check(denied.has_value() && denied->find("ok")->asBool(), "approvals.deny_command");
    check(pollUntil(*host, true, thinking::test::scaledTimeout(5000)),
          "approvals.deny_finishes_with_tool_error");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        const auto toolResults = entriesByKind(state, "tool_result");
        check(toolResults.size() == 1 && toolResults[0].find("isError")->asBool() &&
                  toolResults[0].find("content")->asString() == "user denied",
              "approvals.deny_tool_result_is_error");
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("pendingGate") == nullptr &&
                  live.find("tools")->asArray()[0].find("status")->asString() == "error",
              "approvals.deny_live_error_status");
        const Json approvals = docOf(state, "approvals");
        check(approvals.isObject() && approvals.find(key) != nullptr &&
                  approvals.find(key)->find("decision")->asString() == "deny",
              "approvals.deny_doc_recorded");
        check(hasApprovalResolvedEntry(state, key, "deny"), "approvals.deny_event_entry");
        check(server.hits("/v1/deny") == 2, "approvals.deny_second_request_sent");
    }
    check(host->shutdown().has_value(), "approvals.deny_shutdown");
    std::filesystem::remove_all(base);
}

static void testAutoModeSkipsGate(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-approvals-auto";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string extDir = writeMockExtension(base / "mockext");
    const std::string sessionId = setupSession(root, extDir, server.url("/v1/auto"), "auto");
    if (sessionId.empty()) return;
    auto host = makeHost(root, extDir);
    if (!host) return;
    auto view =
        host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})});
    check(view.has_value(), "approvals.auto_open_view");
    auto input = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("auto")}, {"mode", Json("prompt")}})});
    check(input.has_value(), "approvals.auto_send_input");
    check(pollUntil(*host, true, thinking::test::scaledTimeout(5000)),
          "approvals.auto_finishes_without_gate");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        const auto toolResults = entriesByKind(state, "tool_result");
        check(toolResults.size() == 1 && toolResults[0].find("content")->asString() == "wrote:/d" &&
                  !toolResults[0].find("isError")->asBool(),
              "approvals.auto_tool_result");
        const Json approvals = docOf(state, "approvals");
        check(approvals.isNull() || (approvals.isObject() && approvals.asObject().empty()),
              "approvals.auto_no_gate_entries");
    }
    check(host->shutdown().has_value(), "approvals.auto_shutdown");
    std::filesystem::remove_all(base);
}

int main() {
    MockSseServer server;
    testReadOnlyAskAutoAllows(server);
    testWriteAskAllowAcrossRestart(server);
    testWriteAskDeny(server);
    testAutoModeSkipsGate(server);
    return g_fail == 0 ? 0 : 1;
}
