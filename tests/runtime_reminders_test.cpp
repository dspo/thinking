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
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::sha256Hex;

static int g_fail = 0;
static std::vector<Json> gObservedEvents;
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
                   escapeJsonString(partial) + R"("}})") +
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
              "reminders.mock.bind");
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
        if (path == "/v1/doom") {
            if (hit <= 3) {
                stream = toolStream("call_doom_" + std::to_string(hit), "MockRead", "/a");
            } else {
                stream = textStream("doom final");
            }
        } else if (path == "/v1/budget") {
            stream = textStream("answer budget");
        } else if (path == "/v1/turns") {
            stream = textStream("turn answer");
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

static std::string makeMockExtension(const std::filesystem::path &base) {
    const auto dist = base / "dist";
    std::filesystem::create_directories(dist);
    const std::string source = R"JS(
var __thinkingExtension = { default: {
  name: "remindertools",
  version: "1.0.0",
  tools: [
    { name: "MockRead", description: "Mock read.", parameters: { type: "object" },
      replay: { class: "pure" }, requires: [], readOnly: true,
      execute: function (args) { return { output: "read:" + String((args && args.path) || "") }; } }
  ]
} };
)JS";
    const auto written =
        thinking::kernel::writeAtomicFile((dist / "remindertools-1.0.0.js").string(), source);
    check(written.has_value(), "reminders.setup.write_bundle");
    const std::string manifest =
        canonical(Json(Json::Array{objectOf({{"name", Json("remindertools")},
                                             {"version", Json("1.0.0")},
                                             {"sha256", Json(sha256Hex(source))},
                                             {"file", Json("remindertools-1.0.0.js")}})}));
    const auto manifestWritten =
        thinking::kernel::writeAtomicFile((dist / "manifest.json").string(), manifest);
    check(manifestWritten.has_value(), "reminders.setup.write_manifest");
    return base.string();
}

static std::unique_ptr<Host> makeHost(const std::string &root, const std::string &extDir = "") {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    if (!extDir.empty()) options.extensionsDir = extDir;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "reminders.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static std::string createIdleSession(const std::string &root, const std::string &cwd) {
    auto host = makeHost(root);
    if (!host) return "";
    auto created = host->submit(CommandEnvelope{1, "createSession",
                                                objectOf({{"cwd", Json(cwd)},
                                                          {"title", Json("Reminders Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")},
                                                          {"approvalMode", Json("auto")}})});
    if (!created) {
        check(false, "reminders.create_session");
        return "";
    }
    const std::string sessionId = created->find("sessionId")->asString();
    check(host->shutdown().has_value(), "reminders.setup_shutdown");
    return sessionId;
}

static bool pollLiveIdle(Host &host, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 20);
        if (!events) return false;
        for (const auto &event : *events) {
            if (event.find("type") != nullptr && event.find("type")->asString() == "event" &&
                event.find("name") != nullptr) {
                gObservedEvents.push_back(
                    objectOf({{"name", *event.find("name")},
                              {"payload", event.find("payload") != nullptr ? *event.find("payload")
                                                                           : Json(nullptr)}}));
            }
        }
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

static std::vector<Json> entriesByKind(const thinking::kernel::SessionState &state,
                                       const std::string &kind) {
    std::vector<Json> out;
    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it != state.entries.end() && it->second.kind == kind) out.push_back(it->second.body);
    }
    return out;
}

static std::vector<Json> reminderEntries(const thinking::kernel::SessionState &state,
                                         const std::string &kind = "") {
    std::vector<Json> out;
    for (const auto &body : entriesByKind(state, "custom")) {
        if (body.find("customType") == nullptr ||
            body.find("customType")->asString() != "thinking.reminder") {
            continue;
        }
        const Json *data = body.find("data");
        if (kind.empty() || (data != nullptr && data->find("kind") != nullptr &&
                             data->find("kind")->asString() == kind)) {
            out.push_back(body);
        }
    }
    return out;
}

static void testBudgetReminder(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-reminders-budget";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    const std::string sessionId = createIdleSession(root, work);
    if (sessionId.empty()) return;
    {
        SessionStore store(root);
        auto session = store.openWritable(sessionId);
        if (!session) return;
        Json agent = session->state().docs.at("agent").value;
        agent.asObject().insert_or_assign("contextWindow", Json(100));
        Json compactionCfg =
            objectOf({{"autoCompactThreshold", Json(1000000)}, {"microcompactThreshold", Json(0)}});
        EntryOp pad;
        pad.kind = "user";
        pad.body = objectOf({{"message", objectOf({{"role", Json("user")},
                                                   {"content", Json(std::string(800, 'p'))}})}});
        auto committed =
            session->commit({Op{DocOp{"agent", 1, std::move(agent)}},
                             Op{DocOp{"x.generation.llm", 1,
                                      objectOf({{"url", Json(server.url("/v1/budget"))},
                                                {"wire", Json("anthropic-messages")}})}},
                             Op{DocOp{"x.compaction", 1, std::move(compactionCfg)}}, Op{pad}});
        check(committed.has_value(), "reminders.budget_fixture");
    }
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "reminders.budget_open_view");
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("budget please")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value(), "reminders.budget_send");
    check(pollLiveIdle(*host, thinking::test::scaledTimeout(8000)), "reminders.budget_idle");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        const auto reminders = reminderEntries(state, "budget");
        check(reminders.size() == 1, "reminders.budget_entry_written");
        if (!reminders.empty()) {
            const std::string text = reminders[0].find("data")->find("text")->asString();
            check(text.contains("<harness type=\"budget\">") &&
                      text.contains("approximately 0 tokens remaining"),
                  "reminders.budget_text_shape");
        }
        const Json live = docOf(state, "live");
        const Json *rem = live.isObject() ? live.find("reminders") : nullptr;
        check(rem != nullptr && rem->isObject() && rem->find("budgetTriggered") != nullptr &&
                  rem->find("budgetTriggered")->asArray().size() == 1 &&
                  rem->find("budgetTriggered")->asArray()[0].isInt() &&
                  rem->find("budgetTriggered")->asArray()[0].asInt() == 10,
              "reminders.budget_state_persisted");
    }
    const auto bodies = server.bodies("/v1/budget");
    check(bodies.size() == 1 && bodies[0].contains("<harness type=\\\"budget\\\">") &&
              bodies[0].contains("approximately 0 tokens remaining"),
          "reminders.budget_injected_in_request_body");
    check(host->shutdown().has_value(), "reminders.budget_shutdown");
    std::filesystem::remove_all(base);
}

static void testDoomLoop(MockSseServer &server) {
    gObservedEvents.clear();
    const auto base = std::filesystem::temp_directory_path() / "thinking-reminders-doom";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    const std::string extDir = makeMockExtension(base / "readext");
    const std::string sessionId = createIdleSession(root, work);
    if (sessionId.empty()) return;
    {
        SessionStore store(root);
        auto session = store.openWritable(sessionId);
        if (!session) return;
        auto committed =
            session->commit({Op{DocOp{"x.generation.llm", 1,
                                      objectOf({{"url", Json(server.url("/v1/doom"))},
                                                {"wire", Json("anthropic-messages")}})}}});
        check(committed.has_value(), "reminders.doom_fixture");
    }
    auto host = makeHost(root, extDir);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "reminders.doom_open_view");
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("doom loop")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value(), "reminders.doom_send");
    check(pollLiveIdle(*host, thinking::test::scaledTimeout(10000)), "reminders.doom_idle");
    const auto bodies = server.bodies("/v1/doom");
    check(bodies.size() == 4, "reminders.doom_four_requests");
    if (bodies.size() == 4) {
        check(!bodies[2].contains("<harness type=\\\"doom\\\">") &&
                  bodies[3].contains("<harness type=\\\"doom\\\">") &&
                  bodies[3].contains("MockRead") && bodies[3].contains("3 times in a row"),
              "reminders.doom_reminder_on_fourth_request");
    }
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        const auto reminders = reminderEntries(state, "doom");
        check(reminders.size() == 1, "reminders.doom_single_reminder_entry");
        if (!reminders.empty()) {
            const std::string text = reminders[0].find("data")->find("text")->asString();
            check(text.contains("<harness type=\"doom\">") &&
                      text.contains("called MockRead with the same input 3 times"),
                  "reminders.doom_text_shape");
        }
        int doomEvents = 0;
        bool doomPayload = false;
        for (const auto &event : gObservedEvents) {
            if (event.find("name") == nullptr || !event.find("name")->isString() ||
                event.find("name")->asString() != "doom_loop") {
                continue;
            }
            ++doomEvents;
            const Json *data = event.find("payload");
            if (data != nullptr && data->isObject() && data->find("tool") != nullptr &&
                data->find("tool")->asString() == "MockRead" && data->find("streak") != nullptr &&
                data->find("streak")->asInt() == 3 && data->find("signature") != nullptr &&
                data->find("signature")->asString().starts_with("MockRead:")) {
                doomPayload = true;
            }
        }
        check(doomEvents == 1 && doomPayload, "reminders.doom_loop_event_once");
        const auto assistants = entriesByKind(state, "assistant");
        check(assistants.size() == 4, "reminders.doom_four_assistant_entries");
        bool allDone = true;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.status != "done") allDone = false;
        }
        check(allDone, "reminders.doom_tasks_done");
    }
    check(host->shutdown().has_value(), "reminders.doom_shutdown");
    std::filesystem::remove_all(base);
}

static void testMaxTurns(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-reminders-maxturns";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    const std::string sessionId = createIdleSession(root, work);
    if (sessionId.empty()) return;
    {
        SessionStore store(root);
        auto session = store.openWritable(sessionId);
        if (!session) return;
        Json agent = session->state().docs.at("agent").value;
        agent.asObject().insert_or_assign("maxTurns", Json(1));
        auto committed =
            session->commit({Op{DocOp{"agent", 1, std::move(agent)}},
                             Op{DocOp{"x.generation.llm", 1,
                                      objectOf({{"url", Json(server.url("/v1/turns"))},
                                                {"wire", Json("anthropic-messages")}})}}});
        check(committed.has_value(), "reminders.turns_fixture");
    }
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "reminders.turns_open_view");
    auto input = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("turn")}, {"mode", Json("prompt")}})});
    check(input.has_value(), "reminders.turns_send");
    check(pollLiveIdle(*host, thinking::test::scaledTimeout(8000)), "reminders.turns_idle");
    check(server.bodies("/v1/turns").size() == 1, "reminders.turns_stops_after_one");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runFailure") != nullptr &&
                  live.find("runFailure")->asString() == "turn_limit",
              "reminders.turns_live_run_failure_turn_limit");
        bool taskFailed = false;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.name == "generation" && task.status == "failed" &&
                task.error == "turn_limit") {
                taskFailed = true;
            }
        }
        check(taskFailed, "reminders.turns_task_failed");
        check(entriesByKind(state, "assistant").size() == 1, "reminders.turns_assistant_written");
    }
    check(host->shutdown().has_value(), "reminders.turns_shutdown");
    std::filesystem::remove_all(base);
}

int main() {
    MockSseServer server;
    testBudgetReminder(server);
    testDoomLoop(server);
    testMaxTurns(server);
    return g_fail == 0 ? 0 : 1;
}
