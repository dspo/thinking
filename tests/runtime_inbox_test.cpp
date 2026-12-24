#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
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

static std::string toolStream(const std::string &callId, const std::string &name,
                              const std::string &path) {
    const std::string partial = R"({"path":")" + path + R"("})";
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
              "inbox.mock.bind");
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

    int hits(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = hitsMap.find(path);
        return it == hitsMap.end() ? 0 : it->second;
    }

    std::string bodyAt(const std::string &path, int index) {
        std::scoped_lock lock(mutex);
        const auto it = bodies.find(path);
        if (it == bodies.end() || index < 0 ||
            static_cast<std::size_t>(index) >= it->second.size()) {
            return "";
        }
        return it->second[static_cast<std::size_t>(index)];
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
        int hit = 0;
        {
            std::scoped_lock lock(mutex);
            hit = ++hitsMap[path];
            bodies[path].push_back(body);
        }
        std::string stream;
        if (path == "/v1/queue") {
            if (hit == 1)
                stream = toolStream("call_queue_1", "MockWrite", "/q");
            else if (hit == 2)
                stream = textStream("after steer");
            else
                stream = textStream("after follow_up");
        } else if (path == "/v1/abort") {
            if (hit == 1)
                stream = toolStream("call_abort_1", "MockWrite", "/z");
            else if (hit == 2)
                stream = textStream("resumed after abort");
            else
                stream = textStream("resumed again");
        } else if (path == "/v1/slow") {
            stream = textStream(std::string(6000, 's'));
        } else if (path == "/v1/slowabort") {
            stream = textStream(std::string(6000, 'b'));
        } else {
            stream = textStream("unexpected");
        }
        sendAll(fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
        const bool slow = path == "/v1/slow" || path == "/v1/slowabort";
        for (std::size_t pos = 0; pos < stream.size(); pos += 41) {
            sendAll(fd, stream.substr(pos, 41));
            std::this_thread::sleep_for(std::chrono::milliseconds(slow ? 8 : 1));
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
    std::map<std::string, std::vector<std::string>> bodies;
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
    check(written.has_value(), "inbox.setup.write_bundle");
    const std::string manifest = thinking::kernel::canonical(
        Json(Json::Array{objectOf({{"name", Json("mocktools")},
                                   {"version", Json("1.0.0")},
                                   {"sha256", Json(sha256Hex(source))},
                                   {"file", Json("mocktools-1.0.0.js")}})}));
    const auto writtenManifest =
        thinking::kernel::writeAtomicFile((dist / "manifest.json").string(), manifest);
    check(writtenManifest.has_value(), "inbox.setup.write_manifest");
    return base.string();
}

static std::unique_ptr<Host> makeHost(const std::string &root, const std::string &extDir) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    options.extensionsDir = extDir;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "inbox.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static std::string setupSession(const std::string &root, const std::string &extDir,
                                const std::string &url) {
    auto host = makeHost(root, extDir);
    if (!host) return "";
    auto created = host->submit(CommandEnvelope{1, "createSession",
                                                objectOf({{"cwd", Json(root)},
                                                          {"title", Json("Inbox Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")},
                                                          {"approvalMode", Json("ask")}})});
    if (!created) {
        check(false, "inbox.create_session");
        return "";
    }
    const std::string sessionId = created->find("sessionId")->asString();
    check(host->shutdown().has_value(), "inbox.setup_shutdown");
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    check(session.has_value(), "inbox.setup_open");
    if (session) {
        auto committed = session->commit(
            {Op{DocOp{"x.generation.llm", 1,
                      objectOf({{"url", Json(url)}, {"wire", Json("anthropic-messages")}})}}});
        check(committed.has_value(), "inbox.setup_write_config");
    }
    return sessionId;
}

static bool pollGate(Host &host, std::string &key, std::chrono::milliseconds timeout) {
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
                if (change.find("name") != nullptr && change.find("name")->asString() == "live") {
                    const Json *value = change.find("value");
                    if (value != nullptr && value->isObject() &&
                        value->find("pendingGate") != nullptr &&
                        value->find("pendingGate")->isObject() &&
                        value->find("pendingGate")->find("key") != nullptr) {
                        key = value->find("pendingGate")->find("key")->asString();
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool pollLivePredicate(Host &host, const std::function<bool(const Json &)> &pred,
                              std::chrono::milliseconds timeout) {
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
                if (change.find("name") != nullptr && change.find("name")->asString() == "live") {
                    const Json *value = change.find("value");
                    if (value != nullptr && value->isObject() && pred(*value)) return true;
                }
            }
        }
    }
    return false;
}

static std::vector<std::string> entriesText(const thinking::kernel::SessionState &state,
                                            const std::string &kind) {
    std::vector<std::string> out;
    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it == state.entries.end() || it->second.kind != kind) continue;
        if (kind == "user") {
            const Json *message = it->second.body.find("message");
            const Json *content = message != nullptr ? message->find("content") : nullptr;
            out.push_back(content != nullptr && content->isString() ? content->asString() : "");
        } else if (kind == "assistant") {
            const Json *message = it->second.body.find("message");
            const Json *content = message != nullptr ? message->find("content") : nullptr;
            std::string text;
            if (content != nullptr && content->isArray()) {
                for (const auto &block : content->asArray()) {
                    if (block.find("type") != nullptr && block.find("type")->asString() == "text" &&
                        block.find("text") != nullptr) {
                        text += block.find("text")->asString();
                    }
                }
            }
            out.push_back(text);
        } else {
            out.push_back(thinking::kernel::canonical(it->second.body));
        }
    }
    return out;
}

static Json docOf(const thinking::kernel::SessionState &state, const std::string &name) {
    const auto it = state.docs.find(name);
    return it == state.docs.end() ? Json(nullptr) : it->second.value;
}

static void testSteerFollowUpOrdering(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-inbox-order";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string extDir = writeMockExtension(base / "mockext");
    const std::string sessionId = setupSession(root, extDir, server.url("/v1/queue"));
    if (sessionId.empty()) return;
    auto host = makeHost(root, extDir);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "inbox.order_open_view");
    auto prompt = host->submit(CommandEnvelope{3, "sendInput",
                                               objectOf({{"session", Json(sessionId)},
                                                         {"text", Json("first prompt")},
                                                         {"mode", Json("prompt")}})});
    check(prompt.has_value() && prompt->find("queued")->asBool(), "inbox.order_prompt_queued");
    std::string key;
    check(pollGate(*host, key, thinking::test::scaledTimeout(5000)), "inbox.order_tool_waits_gate");
    auto steer = host->submit(CommandEnvelope{
        4, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("steer msg")}, {"mode", Json("steer")}})});
    check(steer.has_value() && steer->find("queued")->asBool(),
          "inbox.order_steer_queued_while_running");
    auto follow = host->submit(CommandEnvelope{5, "sendInput",
                                               objectOf({{"session", Json(sessionId)},
                                                         {"text", Json("follow up msg")},
                                                         {"mode", Json("follow_up")}})});
    check(follow.has_value() && follow->find("queued")->asBool(),
          "inbox.order_follow_up_queued_while_running");
    auto approved = host->submit(CommandEnvelope{
        6, "approval",
        objectOf({{"session", Json(sessionId)}, {"key", Json(key)}, {"decision", Json("allow")}})});
    check(approved.has_value() && approved->find("ok")->asBool(), "inbox.order_approve");
    check(pollLivePredicate(
              *host,
              [](const Json &live) {
                  return live.find("status") != nullptr && live.find("status")->isString() &&
                         live.find("status")->asString() == "idle" &&
                         (live.find("runId") == nullptr || live.find("runId")->isNull());
              },
              thinking::test::scaledTimeout(5000)),
          "inbox.order_run_finishes_idle");
    check(server.hits("/v1/queue") == 3, "inbox.order_three_model_requests");
    const std::string body0 = server.bodyAt("/v1/queue", 0);
    const std::string body1 = server.bodyAt("/v1/queue", 1);
    const std::string body2 = server.bodyAt("/v1/queue", 2);
    check(body0.contains("first prompt") && !body0.contains("steer msg") &&
              !body0.contains("follow up msg"),
          "inbox.order_request1_only_initial_prompt");
    check(body1.contains("steer msg") && body1.contains("tool_result") &&
              body1.contains("call_queue_1") && !body1.contains("follow up msg"),
          "inbox.order_request2_after_steer_drain");
    check(body2.contains("follow up msg") && body2.contains("steer msg") &&
              body2.contains("tool_result"),
          "inbox.order_request3_after_turn_end_follow_up");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        const auto userTexts = entriesText(state, "user");
        check(userTexts.size() == 3 && userTexts[0] == "first prompt" &&
                  userTexts[1] == "steer msg" && userTexts[2] == "follow up msg",
              "inbox.order_user_entries_fifo");
        const auto assistantTexts = entriesText(state, "assistant");
        check(assistantTexts.size() == 3, "inbox.order_three_assistant_entries");
        const Json inbox = docOf(state, "inbox");
        bool allDelivered = inbox.isArray() && inbox.asArray().size() == 3;
        if (allDelivered) {
            for (const auto &item : inbox.asArray()) {
                if (item.find("state") == nullptr ||
                    item.find("state")->asString() != "delivered") {
                    allDelivered = false;
                }
            }
        }
        check(allDelivered, "inbox.order_inbox_all_delivered");
        bool allTasksDone = true;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.status != "done") allTasksDone = false;
        }
        check(allTasksDone, "inbox.order_all_tasks_done");
    }
    check(host->shutdown().has_value(), "inbox.order_shutdown");
    std::filesystem::remove_all(base);
}

static void testAbortAndParkedQueue(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-inbox-abort";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string extDir = writeMockExtension(base / "mockext");
    const std::string sessionId = setupSession(root, extDir, server.url("/v1/abort"));
    if (sessionId.empty()) return;
    auto host = makeHost(root, extDir);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "inbox.abort_open_view");
    auto prompt = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("abort me")}, {"mode", Json("prompt")}})});
    check(prompt.has_value(), "inbox.abort_prompt_queued");
    std::string key;
    check(pollGate(*host, key, thinking::test::scaledTimeout(5000)), "inbox.abort_gate_pending");
    auto parkedSteer = host->submit(CommandEnvelope{4, "sendInput",
                                                    objectOf({{"session", Json(sessionId)},
                                                              {"text", Json("parked steer")},
                                                              {"mode", Json("steer")}})});
    check(parkedSteer.has_value(), "inbox.abort_steer_queued");
    auto parkedFollow = host->submit(CommandEnvelope{5, "sendInput",
                                                     objectOf({{"session", Json(sessionId)},
                                                               {"text", Json("parked follow")},
                                                               {"mode", Json("follow_up")}})});
    check(parkedFollow.has_value(), "inbox.abort_follow_up_queued");
    auto aborted =
        host->submit(CommandEnvelope{6, "abort", objectOf({{"session", Json(sessionId)}})});
    check(aborted.has_value() && aborted->find("aborted")->asBool(), "inbox.abort_command");
    check(pollLivePredicate(
              *host,
              [](const Json &live) {
                  return live.find("runFailure") != nullptr &&
                         live.find("runFailure")->isString() &&
                         live.find("runFailure")->asString() == "aborted";
              },
              thinking::test::scaledTimeout(5000)),
          "inbox.abort_live_committed");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runId")->isNull() &&
                  live.find("runFailure")->asString() == "aborted" &&
                  live.find("pendingGate") == nullptr,
              "inbox.abort_live_idle_run_failure");
        bool generationFailed = false;
        bool toolFailed = false;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.name == "generation" && task.status == "failed" &&
                task.errorKind == "aborted") {
                generationFailed = true;
            }
            if (task.name == "tool" && task.status == "failed" && task.errorKind == "aborted") {
                toolFailed = true;
            }
        }
        check(generationFailed, "inbox.abort_generation_task_aborted");
        check(toolFailed, "inbox.abort_tool_task_aborted");
        const Json inbox = docOf(state, "inbox");
        bool promptDelivered = false;
        bool parkedKept = false;
        if (inbox.isArray()) {
            for (const auto &item : inbox.asArray()) {
                const std::string content =
                    item.find("content") != nullptr ? item.find("content")->asString() : "";
                const std::string itemState =
                    item.find("state") != nullptr ? item.find("state")->asString() : "";
                if (content == "abort me" && itemState == "delivered") promptDelivered = true;
                if ((content == "parked steer" || content == "parked follow") &&
                    itemState == "queued") {
                    parkedKept = true;
                }
            }
        }
        check(promptDelivered, "inbox.abort_consumed_prompt_stays_delivered");
        check(parkedKept, "inbox.abort_unconsumed_queue_retained");
    }
    // 新 run 应消费跨 run 保留的 queued 项，而不是丢弃。
    auto secondRun = host->submit(CommandEnvelope{7, "sendInput",
                                                  objectOf({{"session", Json(sessionId)},
                                                            {"text", Json("second run prompt")},
                                                            {"mode", Json("prompt")}})});
    check(secondRun.has_value() && secondRun->find("queued")->asBool(),
          "inbox.abort_new_run_queued");
    // 等待新 run 最终空闲（可能经过 parked follow_up 循环）。
    const auto deadline = std::chrono::steady_clock::now() + thinking::test::scaledTimeout(5000);
    bool secondFinished = false;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host->poll(128, 20);
        if (!events) break;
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
                    (value->find("runId") == nullptr || value->find("runId")->isNull()) &&
                    (value->find("runFailure") == nullptr ||
                     !value->find("runFailure")->isString())) {
                    secondFinished = true;
                }
            }
        }
        if (secondFinished) break;
    }
    check(secondFinished, "inbox.abort_new_run_finishes_idle");
    auto ro2 = store.openReadOnly(sessionId);
    if (ro2) {
        const auto userTexts = entriesText(ro2->state(), "user");
        check(std::ranges::find(userTexts, "parked steer") != userTexts.end() &&
                  userTexts.front() == "abort me",
              "inbox.abort_parked_consumed_by_next_run");
        check(std::ranges::find(userTexts, "abort me") != userTexts.end(),
              "inbox.abort_previous_user_retained");
        const auto assistantTexts = entriesText(ro2->state(), "assistant");
        check(assistantTexts.size() >= 2, "inbox.abort_next_run_assistant");
        const Json live = docOf(ro2->state(), "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runId")->isNull() &&
                  (live.find("runFailure") == nullptr || !live.find("runFailure")->isString()),
              "inbox.abort_next_run_cleared_run_failure");
    }
    check(host->shutdown().has_value(), "inbox.abort_shutdown");
    std::filesystem::remove_all(base);
}

static bool pollLivePatch(Host &host, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 20);
        if (!events) return false;
        for (const auto &event : *events) {
            if (event.find("type") != nullptr && event.find("type")->isString() &&
                event.find("type")->asString() == "live.patch") {
                return true;
            }
        }
    }
    return false;
}

static void testSubmitDuringStreaming(MockSseServer &server) {
    // 流式请求进行中 submit(steer/abort) 立即返回（不被 commandMutex/长活 step 阻塞）。
    const auto base = std::filesystem::temp_directory_path() / "thinking-inbox-concurrent";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string extDir = writeMockExtension(base / "mockext");
    const std::string sessionId = setupSession(root, extDir, server.url("/v1/slow"));
    if (sessionId.empty()) return;
    auto host = makeHost(root, extDir);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "inbox.concurrent_open_view");
    auto prompt = host->submit(CommandEnvelope{3, "sendInput",
                                               objectOf({{"session", Json(sessionId)},
                                                         {"text", Json("first slow")},
                                                         {"mode", Json("prompt")}})});
    check(prompt.has_value(), "inbox.concurrent_send_prompt");
    check(pollLivePatch(*host, thinking::test::scaledTimeout(10000)),
          "inbox.concurrent_stream_started");
    const auto t0 = std::chrono::steady_clock::now();
    auto steer = host->submit(CommandEnvelope{4, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("steer during stream")},
                                                        {"mode", Json("steer")}})});
    const auto steerMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    check(steer.has_value() && steer->find("queued") != nullptr &&
              steer->find("queued")->asBool() && steer->find("deferred") != nullptr &&
              steer->find("deferred")->asBool() && steer->find("inboxId") == nullptr &&
              steerMs < 200,
          "inbox.concurrent_steer_returns_fast");
    // 让当前慢流结束，确认排队的 steer 被下一安全点落盘并启动下一 turn。
    bool steerApplied = false;
    const auto steerDeadline =
        std::chrono::steady_clock::now() + thinking::test::scaledTimeout(10000);
    while (std::chrono::steady_clock::now() < steerDeadline) {
        auto polled = host->poll(64, 5);
        (void)polled;
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto users = entriesText(ro->state(), "user");
            if (std::ranges::find(users, "steer during stream") != users.end()) {
                steerApplied = true;
                break;
            }
        }
    }
    check(steerApplied, "inbox.concurrent_steer_applied");
    check(pollLivePredicate(
              *host,
              [](const Json &live) {
                  return live.find("status") != nullptr && live.find("status")->isString() &&
                         live.find("status")->asString() == "idle" &&
                         (live.find("runId") == nullptr || live.find("runId")->isNull());
              },
              thinking::test::scaledTimeout(10000)),
          "inbox.concurrent_idle_after_steer");
    auto prompt2 = host->submit(CommandEnvelope{5, "sendInput",
                                                objectOf({{"session", Json(sessionId)},
                                                          {"text", Json("second slow")},
                                                          {"mode", Json("prompt")}})});
    check(prompt2.has_value(), "inbox.concurrent_send_prompt2");
    check(pollLivePatch(*host, thinking::test::scaledTimeout(10000)),
          "inbox.concurrent_stream2_started");
    auto queuedInvoke = host->submit(CommandEnvelope{7, "invoke",
                                                     objectOf({{"session", Json(sessionId)},
                                                               {"command", Json("no_such_command")},
                                                               {"args", Json::object()}})});
    check(queuedInvoke.has_value() && queuedInvoke->find("ok") != nullptr &&
              queuedInvoke->find("ok")->asBool() && queuedInvoke->find("deferred") != nullptr &&
              queuedInvoke->find("deferred")->asBool(),
          "inbox.concurrent_deferred_ack");
    const auto t1 = std::chrono::steady_clock::now();
    auto aborted =
        host->submit(CommandEnvelope{6, "abort", objectOf({{"session", Json(sessionId)}})});
    const auto abortMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1)
            .count();
    check(aborted.has_value() && aborted->find("aborted") != nullptr &&
              aborted->find("aborted")->asBool() && aborted->find("deferred") != nullptr &&
              aborted->find("deferred")->asBool() && abortMs < 200,
          "inbox.concurrent_abort_returns_fast");
    bool abortedSettled = false;
    bool deferredErrorObserved = false;
    const auto settleDeadline =
        std::chrono::steady_clock::now() + thinking::test::scaledTimeout(5000);
    while (std::chrono::steady_clock::now() < settleDeadline) {
        if (auto events = host->poll(128, 5)) {
            for (const auto &event : *events) {
                const Json *type = event.find("type");
                if (type == nullptr || !type->isString() || type->asString() != "error") continue;
                const Json *code = event.find("code");
                const Json *commandId = event.find("commandId");
                if (code != nullptr && code->isString() && code->asString() == "unknown_command" &&
                    commandId != nullptr && commandId->isInt() && commandId->asInt() == 7) {
                    deferredErrorObserved = true;
                }
            }
        }
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto liveIt = ro->state().docs.find("live");
            if (liveIt != ro->state().docs.end() && liveIt->second.value.isObject()) {
                const Json *failure = liveIt->second.value.find("runFailure");
                if (failure != nullptr && failure->isString() && failure->asString() == "aborted") {
                    abortedSettled = true;
                }
            }
        }
        if (abortedSettled && deferredErrorObserved) break;
    }
    check(abortedSettled, "inbox.concurrent_abort_settles");
    check(deferredErrorObserved, "inbox.concurrent_deferred_error_event");
    check(host->shutdown().has_value(), "inbox.concurrent_shutdown");
    std::filesystem::remove_all(base);
}

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    MockSseServer server;
    testSteerFollowUpOrdering(server);
    testAbortAndParkedQueue(server);
    testSubmitDuringStreaming(server);
    return g_fail == 0 ? 0 : 1;
}
