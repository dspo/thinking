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
#include "kernel/signal/sha256.h"
#include "support/timeout.h"
#include "thinking/host.h"
#include "thinking/session.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::SessionStore;
using thinking::kernel::arrayOf;
using thinking::kernel::canonical;
using thinking::kernel::DocOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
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

static std::string toolStream(const std::string &callId, const std::string &name,
                              const Json &input) {
    const std::string partial = canonical(input);
    const std::size_t split = partial.size() / 2;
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
                   escapeJsonString(partial.substr(0, split)) + R"("}})") +
           sseEvent(
               "content_block_delta",
               std::string(
                   R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":")") +
                   escapeJsonString(partial.substr(split)) + R"("}})") +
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
              "subagent.mock.bind");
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

    std::vector<std::string> bodies(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = bodiesMap.find(path);
        return it == bodiesMap.end() ? std::vector<std::string>{} : it->second;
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
        std::size_t hit = 0;
        {
            std::scoped_lock lock(mutex);
            auto &list = bodiesMap[path];
            list.push_back(body);
            hit = list.size();
        }
        std::string stream;
        if (path == "/v1/sf") {
            if (hit == 1) {
                stream =
                    toolStream("call_sub_f", "dispatch",
                               objectOf({{"task", Json("child say ok")}, {"mode", Json("fresh")}}));
            } else if (hit == 2) {
                stream = textStream("child fresh reply");
            } else {
                stream = textStream("parent fresh done");
            }
        } else if (path == "/v1/sh") {
            if (hit == 1) {
                stream = toolStream(
                    "call_sub_h", "dispatch",
                    objectOf({{"task", Json("child say ok")}, {"mode", Json("history_seeded")}}));
            } else if (hit == 2) {
                stream = textStream("child hist reply");
            } else {
                stream = textStream("parent hist done");
            }
        } else if (path == "/v1/sbg") {
            if (body.contains("parent background start") && body.contains("tool_result")) {
                stream = textStream("parent background done");
            } else if (body.contains("parent background start")) {
                stream = toolStream(
                    "call_sub_bg", "dispatch",
                    objectOf({{"task", Json("background child")}, {"mode", Json("background")}}));
            } else {
                stream = textStream("background child done");
            }
        } else if (path == "/v1/sabort") {
            if (hit == 1) {
                stream = toolStream(
                    "call_sub_a", "dispatch",
                    objectOf({{"task", Json("child wait abort")}, {"mode", Json("fresh")}}));
            } else {
                stream = toolStream("call_wait", "MockGateWrite", Json::object());
            }
        } else {
            stream = textStream("unexpected");
        }
        sendAll(fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
        for (std::size_t pos = 0; pos < stream.size(); pos += 41) {
            sendAll(fd, stream.substr(pos, 41));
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
    std::map<std::string, std::vector<std::string>> bodiesMap;
};

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

static std::string makeGateExtension(const std::filesystem::path &base) {
    const auto dist = base / "dist";
    std::filesystem::create_directories(dist);
    const std::string source = R"JS(
var __thinkingExtension = { default: {
  name: "gatetools",
  version: "1.0.0",
  tools: [
    { name: "MockGateWrite", description: "Gate write.", parameters: { type: "object" },
      replay: { class: "atMostOnce" }, requires: [], requiresApproval: true,
      execute: function () { return { output: "gate-ok" }; } }
  ]
} };
)JS";
    const auto written =
        thinking::kernel::writeAtomicFile((dist / "gatetools-1.0.0.js").string(), source);
    check(written.has_value(), "subagent.setup.write_bundle");
    const std::string manifest =
        canonical(Json(Json::Array{objectOf({{"name", Json("gatetools")},
                                             {"version", Json("1.0.0")},
                                             {"sha256", Json(sha256Hex(source))},
                                             {"file", Json("gatetools-1.0.0.js")}})}));
    const auto manifestWritten =
        thinking::kernel::writeAtomicFile((dist / "manifest.json").string(), manifest);
    check(manifestWritten.has_value(), "subagent.setup.write_manifest");
    return base.string();
}

static std::unique_ptr<Host> makeHost(const std::string &root, const std::string &extDir) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    if (!extDir.empty()) options.extensionsDir = extDir;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "subagent.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static std::string createIdleSession(const std::string &root, const std::string &cwd,
                                     const std::string &approvalMode) {
    auto host = makeHost(root, "");
    if (!host) return "";
    auto created = host->submit(CommandEnvelope{1, "createSession",
                                                objectOf({{"cwd", Json(cwd)},
                                                          {"title", Json("Subagent Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")},
                                                          {"approvalMode", Json(approvalMode)}})});
    if (!created) {
        check(false, "subagent.create_session");
        return "";
    }
    const std::string sessionId = created->find("sessionId")->asString();
    check(host->shutdown().has_value(), "subagent.setup_shutdown");
    return sessionId;
}

static void writeConfig(const std::string &root, const std::string &sessionId,
                        const std::string &url) {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) {
        check(false, "subagent.open_config");
        return;
    }
    auto committed = session->commit(
        {Op{DocOp{"x.generation.llm", 1,
                  objectOf({{"url", Json(url)}, {"wire", Json("anthropic-messages")}})}},
         Op{DocOp{"x.compaction", 1, objectOf({{"autoCompactThreshold", Json(100000000)}})}}});
    check(committed.has_value(), "subagent.write_config");
}

static bool pollLiveIdle(Host &host, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 20);
        if (!events) return false;
        for (const auto &event : *events) {
            if (event.find("type") == nullptr || event.find("type")->asString() != "view.commit") {
                continue;
            }
            const Json *docs = event.find("docs");
            if (docs == nullptr || !docs->isArray()) continue;
            for (const auto &change : docs->asArray()) {
                if (change.find("name") == nullptr || change.find("name")->asString() != "live") {
                    continue;
                }
                const Json *value = change.find("value");
                if (value != nullptr && value->isObject() && value->find("status") != nullptr &&
                    value->find("status")->asString() == "idle" &&
                    (value->find("runId") == nullptr || value->find("runId")->isNull())) {
                    return true;
                }
            }
        }
    }
    return false;
}

static Json docOf(const thinking::kernel::SessionState &state, const std::string &name) {
    const auto it = state.docs.find(name);
    return it == state.docs.end() ? Json(nullptr) : it->second.value;
}

static std::vector<std::string> childSessions(const std::string &root,
                                              const std::string &parentId) {
    std::vector<std::string> children;
    SessionStore store(root);
    auto ids = store.listSessions();
    if (!ids) return children;
    for (const auto &id : *ids) {
        if (id == parentId) continue;
        auto ro = store.openReadOnly(id);
        if (!ro) continue;
        const Json meta = docOf(ro->state(), "meta");
        if (meta.isObject() && meta.find("parent") != nullptr && meta.find("parent")->isString() &&
            meta.find("parent")->asString() == parentId) {
            children.push_back(id);
        }
    }
    return children;
}

static std::string firstToolResultContent(const thinking::kernel::SessionState &state) {
    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it == state.entries.end() || it->second.kind != "tool_result") continue;
        const Json *content = it->second.body.find("content");
        if (content != nullptr && content->isString()) return content->asString();
        if (content != nullptr) return canonical(*content);
    }
    return "";
}

static const thinking::kernel::TaskRecord *findTaskByName(
    const thinking::kernel::SessionState &state, const std::string &name) {
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        if (task.name == name) return &task;
    }
    return nullptr;
}

static Json findToolLive(const thinking::kernel::SessionState &state, const std::string &callId) {
    const Json live = docOf(state, "live");
    if (!live.isObject()) return Json(nullptr);
    const Json *tools = live.find("tools");
    if (tools == nullptr || !tools->isArray()) return Json(nullptr);
    for (const auto &item : tools->asArray()) {
        if (!item.isObject()) continue;
        const Json *id = item.find("callId");
        if (id != nullptr && id->isString() && id->asString() == callId) return item;
    }
    return Json(nullptr);
}

static std::string lastAssistantText(const thinking::kernel::SessionState &state) {
    std::string text;
    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it == state.entries.end() || it->second.kind != "assistant") continue;
        text.clear();
        const Json *content = it->second.body.find("message")->find("content");
        if (content != nullptr && content->isArray()) {
            for (const auto &block : content->asArray()) {
                if (block.find("type") != nullptr && block.find("type")->asString() == "text") {
                    text += block.find("text")->asString();
                }
            }
        }
    }
    return text;
}

static void testDispatchFreshAndHistory(MockSseServer &server, const std::string &root,
                                        const std::string &work) {
    for (const bool history : {false, true}) {
        const std::string tag = history ? "hist" : "fresh";
        const std::string sessionId = createIdleSession(root, work, "auto");
        if (sessionId.empty()) return;
        writeConfig(root, sessionId, server.url(history ? "/v1/sh" : "/v1/sf"));
        auto host = makeHost(root, "");
        if (!host) return;
        check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
                  .has_value(),
              ("subagent." + tag + ".open_view").c_str());
        auto input = host->submit(CommandEnvelope{
            3, "sendInput",
            objectOf({{"session", Json(sessionId)},
                      {"text", Json(history ? "PARENT-HISTORY-MARKER" : "PARENT-FRESH-PROMPT")},
                      {"mode", Json("prompt")}})});
        check(input.has_value(), ("subagent." + tag + ".send").c_str());
        check(pollLiveIdle(*host, thinking::test::scaledTimeout(10000)),
              ("subagent." + tag + ".idle").c_str());
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        const std::string resultText = ro ? firstToolResultContent(ro->state()) : "";
        check(resultText == (history ? "child hist reply" : "child fresh reply"),
              ("subagent." + tag + ".tool_result").c_str());
        check(ro && lastAssistantText(ro->state()) ==
                        (history ? "parent hist done" : "parent fresh done"),
              ("subagent." + tag + ".parent_final").c_str());
        const auto children = childSessions(root, sessionId);
        check(children.size() == 1, ("subagent." + tag + ".one_child").c_str());
        if (!children.empty()) {
            const std::string &childId = children[0];
            auto childRo = store.openReadOnly(childId);
            if (childRo) {
                const Json meta = docOf(childRo->state(), "meta");
                check(meta.isObject() && meta.find("parent")->asString() == sessionId &&
                          meta.find("ownerTaskId") != nullptr && meta.find("forkedFrom") != nullptr,
                      ("subagent." + tag + ".child_meta").c_str());
                if (history) {
                    check(meta.find("forkedFrom")->isString(),
                          "subagent.hist.forked_from_parent_head");
                } else {
                    check(meta.find("forkedFrom")->isNull(), "subagent.fresh.forked_from_null");
                }
                check(docOf(childRo->state(), "live").find("status")->asString() == "idle",
                      ("subagent." + tag + ".child_idle").c_str());
            }
            const auto *subTask = ro ? findTaskByName(ro->state(), "subagent") : nullptr;
            const std::string expectChild = history ? "child hist reply" : "child fresh reply";
            check(subTask != nullptr && subTask->status == "done" && subTask->result.has_value() &&
                      subTask->result->isObject() && subTask->result->find("ok") != nullptr &&
                      subTask->result->find("ok")->asBool() &&
                      subTask->result->find("text") != nullptr &&
                      subTask->result->find("text")->asString() == expectChild,
                  ("subagent." + tag + ".subagent_task_done").c_str());
            check(subTask != nullptr && subTask->owner.has_value() && !subTask->owner->empty(),
                  ("subagent." + tag + ".subagent_task_owned").c_str());
            if (subTask != nullptr) {
                auto childRo2 = store.openReadOnly(childId);
                if (childRo2) {
                    const Json meta2 = docOf(childRo2->state(), "meta");
                    const Json *owner = meta2.find("ownerTaskId");
                    check(owner != nullptr && owner->isString() && owner->asString() == subTask->id,
                          ("subagent." + tag + ".owner_task_id").c_str());
                }
            }
            if (ro) {
                const Json toolLive =
                    findToolLive(ro->state(), history ? "call_sub_h" : "call_sub_f");
                const Json *childSession =
                    toolLive.isObject() ? toolLive.find("childSession") : nullptr;
                check(toolLive.isObject() && childSession != nullptr && childSession->isString() &&
                          childSession->asString() == childId,
                      ("subagent." + tag + ".tool_child_link").c_str());
                check(!ro->state().signals.contains("subagent:" + childId),
                      ("subagent." + tag + ".sync_no_signal").c_str());
            }
            const auto bodies = server.bodies(history ? "/v1/sh" : "/v1/sf");
            check(bodies.size() == 3, ("subagent." + tag + ".three_requests").c_str());
            if (bodies.size() == 3) {
                const std::string marker =
                    history ? "PARENT-HISTORY-MARKER" : "PARENT-FRESH-PROMPT";
                if (history) {
                    check(bodies[1].contains(marker) && bodies[1].contains("child say ok"),
                          "subagent.hist.child_sees_parent_history");
                } else {
                    check(!bodies[1].contains(marker) && bodies[1].contains("child say ok"),
                          "subagent.fresh.child_isolated");
                }
            }
            // 子会话只读视图不启写。
            auto view = host->submit(CommandEnvelope{
                4, "openView", objectOf({{"session", Json(childId)}, {"readOnly", Json(true)}})});
            check(view.has_value(), ("subagent." + tag + ".child_view").c_str());
            auto writeAttempt = host->submit(CommandEnvelope{5, "sendInput",
                                                             objectOf({{"session", Json(childId)},
                                                                       {"text", Json("nope")},
                                                                       {"mode", Json("prompt")}})});
            check(!writeAttempt && writeAttempt.error().code == "read_only",
                  ("subagent." + tag + ".child_view_read_only").c_str());
        }
        check(host->shutdown().has_value(), ("subagent." + tag + ".shutdown").c_str());
    }
}

static void testBackground(MockSseServer &server, const std::string &root,
                           const std::string &work) {
    const std::string sessionId = createIdleSession(root, work, "auto");
    if (sessionId.empty()) return;
    writeConfig(root, sessionId, server.url("/v1/sbg"));
    auto host = makeHost(root, "");
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "subagent.bg.open_view");
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("parent background start")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value(), "subagent.bg.send");
    check(pollLiveIdle(*host, thinking::test::scaledTimeout(10000)), "subagent.bg.parent_idle");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    const std::string resultText = ro ? firstToolResultContent(ro->state()) : "";
    check(resultText.contains("\"background\":true") && resultText.contains("\"sessionId\""),
          "subagent.bg.tool_result_immediate");
    const auto children = childSessions(root, sessionId);
    check(children.size() == 1, "subagent.bg.one_child");
    if (!children.empty()) {
        const std::string &childId = children[0];
        const std::string signalKey = "subagent:" + childId;
        bool signalFound = false;
        bool childDone = false;
        bool subTaskDone = false;
        std::string subTaskId;
        const auto deadline =
            std::chrono::steady_clock::now() + thinking::test::scaledTimeout(10000);
        while (std::chrono::steady_clock::now() < deadline) {
            auto parentRo = store.openReadOnly(sessionId);
            auto childRo = store.openReadOnly(childId);
            if (parentRo && childRo) {
                if (parentRo->state().signals.contains(signalKey)) signalFound = true;
                const Json childLive = docOf(childRo->state(), "live");
                if (childLive.isObject() && childLive.find("status") != nullptr &&
                    childLive.find("status")->asString() == "idle") {
                    childDone = true;
                }
                const auto *subTask = findTaskByName(parentRo->state(), "subagent");
                if (subTask != nullptr && subTask->status == "done") {
                    subTaskDone = true;
                    subTaskId = subTask->id;
                }
                if (signalFound && childDone && subTaskDone) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(childDone, "subagent.bg.child_done");
        check(signalFound, "subagent.bg.parent_signal_written");
        check(subTaskDone, "subagent.bg.subagent_task_done");
        auto parentRo = store.openReadOnly(sessionId);
        if (parentRo && parentRo->state().signals.contains(signalKey)) {
            const auto &signal = parentRo->state().signals.at(signalKey);
            check(signal.name == "subagent" && signal.version == 1 &&
                      signal.value.find("ok") != nullptr && signal.value.find("ok")->asBool() &&
                      signal.value.find("text") != nullptr &&
                      signal.value.find("text")->asString() == "background child done",
                  "subagent.bg.signal_result");
        }
        if (parentRo) {
            const auto *subTask = findTaskByName(parentRo->state(), "subagent");
            check(subTask != nullptr && !subTask->owner.has_value() &&
                      subTask->result.has_value() && subTask->result->isObject() &&
                      subTask->result->find("text") != nullptr &&
                      subTask->result->find("text")->asString() == "background child done",
                  "subagent.bg.subagent_task_result");
            check(
                resultText.contains("\"sessionId\":\"" + childId + "\"") &&
                    (subTaskId.empty() || resultText.contains("\"taskId\":\"" + subTaskId + "\"")),
                "subagent.bg.tool_result_ids");
            auto childRo = store.openReadOnly(childId);
            if (childRo) {
                const Json meta = docOf(childRo->state(), "meta");
                const Json *owner = meta.find("ownerTaskId");
                check(owner != nullptr && owner->isString() && !subTaskId.empty() &&
                          owner->asString() == subTaskId,
                      "subagent.bg.owner_task_id");
            }
            const Json toolLive = findToolLive(parentRo->state(), "call_sub_bg");
            const Json *childSession =
                toolLive.isObject() ? toolLive.find("childSession") : nullptr;
            check(toolLive.isObject() && childSession != nullptr && childSession->isString() &&
                      childSession->asString() == childId,
                  "subagent.bg.tool_child_link");
        }
        bool finishedEvent = false;
        const auto eventDeadline =
            std::chrono::steady_clock::now() + thinking::test::scaledTimeout(2000);
        while (std::chrono::steady_clock::now() < eventDeadline && !finishedEvent) {
            auto events = host->poll(128, 20);
            if (!events) break;
            for (const auto &event : *events) {
                if (event.find("type") == nullptr || event.find("type")->asString() != "event") {
                    continue;
                }
                if (event.find("name") == nullptr ||
                    event.find("name")->asString() != "subagent_finished") {
                    continue;
                }
                const Json *payload = event.find("payload");
                if (payload != nullptr && payload->isObject() &&
                    payload->find("sessionId") != nullptr &&
                    payload->find("sessionId")->asString() == childId) {
                    finishedEvent = true;
                }
            }
        }
        check(finishedEvent, "subagent.bg.finished_event");
        check(parentRo && lastAssistantText(parentRo->state()) == "parent background done",
              "subagent.bg.parent_not_blocked");
    }
    check(host->shutdown().has_value(), "subagent.bg.shutdown");
}

static void testAbortCascade(MockSseServer &server, const std::string &root,
                             const std::string &work, const std::string &extDir) {
    const std::string sessionId = createIdleSession(root, work, "ask");
    if (sessionId.empty()) return;
    writeConfig(root, sessionId, server.url("/v1/sabort"));
    auto host = makeHost(root, extDir);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "subagent.abort.open_view");
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("abort parent")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value(), "subagent.abort.send");
    SessionStore store(root);
    std::string childId;
    bool childGate = false;
    const auto deadline = std::chrono::steady_clock::now() + thinking::test::scaledTimeout(10000);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto children = childSessions(root, sessionId);
        if (!children.empty()) {
            childId = children[0];
            auto childRo = store.openReadOnly(childId);
            if (childRo) {
                const Json live = docOf(childRo->state(), "live");
                if (live.isObject() && live.find("pendingGate") != nullptr &&
                    live.find("pendingGate")->isObject()) {
                    childGate = true;
                    break;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(!childId.empty(), "subagent.abort.child_created");
    check(childGate, "subagent.abort.child_waiting_gate");
    auto aborted =
        host->submit(CommandEnvelope{4, "abort", objectOf({{"session", Json(sessionId)}})});
    check(aborted.has_value() && aborted->find("aborted")->asBool(), "subagent.abort.command");
    if (!childId.empty()) {
        auto parentRo = store.openReadOnly(sessionId);
        auto childRo = store.openReadOnly(childId);
        check(parentRo && docOf(parentRo->state(), "live").find("runFailure") != nullptr &&
                  docOf(parentRo->state(), "live").find("runFailure")->asString() == "aborted",
              "subagent.abort.parent_live_aborted");
        check(childRo && docOf(childRo->state(), "live").find("runFailure") != nullptr &&
                  docOf(childRo->state(), "live").find("runFailure")->asString() == "aborted",
              "subagent.abort.child_live_aborted");
        if (childRo) {
            bool childGenFailed = false;
            bool childToolFailed = false;
            for (const auto &[id, task] : childRo->state().tasks) {
                (void)id;
                if (task.status == "failed" && task.errorKind == "aborted") {
                    if (task.name == "generation") childGenFailed = true;
                    if (task.name == "tool") childToolFailed = true;
                }
            }
            check(childGenFailed && childToolFailed, "subagent.abort.child_tasks_aborted");
            check(docOf(childRo->state(), "live").find("pendingGate") == nullptr,
                  "subagent.abort.child_pending_gate_cleared");
        }
        if (parentRo) {
            bool parentTasksAborted = true;
            for (const auto &[id, task] : parentRo->state().tasks) {
                (void)id;
                if (task.status != "failed" || task.errorKind != "aborted")
                    parentTasksAborted = false;
            }
            check(parentTasksAborted, "subagent.abort.parent_tasks_aborted");
        }
    }
    check(host->shutdown().has_value(), "subagent.abort.shutdown");
}

int main() {
    MockSseServer server;
    const auto base = std::filesystem::temp_directory_path() / "thinking-subagent-test";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    const std::string extDir = makeGateExtension(base / "gateext");
    testDispatchFreshAndHistory(server, root, work);
    testBackground(server, root, work);
    testAbortCascade(server, root, work, extDir);
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
