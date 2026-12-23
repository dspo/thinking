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

#include "../support/timeout.h"
#include "kernel/common/hash.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/recipe/recipe.h"
#include "thinking/host.h"
#include "thinking/session.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::SessionStore;
using thinking::kernel::DocOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::RecipeRecord;
using thinking::kernel::xxh3_hex;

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
    out.reserve(text.size() + 8);
    for (const char c : text) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

static std::string toolUseStream(const std::string &callId, const std::string &name,
                                 const Json &input) {
    const std::string partial = thinking::kernel::canonical(input);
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
              "e2e.mock.bind");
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

    std::vector<std::string> mainBodies(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = mainMap.find(path);
        return it == mainMap.end() ? std::vector<std::string>{} : it->second;
    }

    std::vector<std::string> summaryBodies(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = summaryMap.find(path);
        return it == summaryMap.end() ? std::vector<std::string>{} : it->second;
    }

private:
    static void sendAll(int fd, const std::string &data) {
        std::size_t sent = 0;
        while (sent < data.size()) {
            const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) return;
            sent += static_cast<std::size_t>(n);
        }
    }

    static void sendJson(int fd, int status, const std::string &body) {
        sendAll(fd, "HTTP/1.1 " + std::to_string(status) +
                        " Error\r\nContent-Type: application/json\r\nContent-Length: " +
                        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
    }

    static void sendSse(int fd, const std::string &stream) {
        sendAll(fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
        sendAll(fd, stream);
    }

    static std::string editPatchFromBody(const std::string &body) {
        const std::size_t hashPos = body.find("hello.txt#");
        if (hashPos == std::string::npos) return "[missing#000000]\n";
        const std::size_t open = body.rfind('[', hashPos);
        const std::size_t close = body.find(']', hashPos);
        if (open == std::string::npos || close == std::string::npos || close <= open) {
            return "[missing#000000]\n";
        }
        const std::string header = body.substr(open, close - open + 1);
        return header + "\nPUT 2.=2:\n+EDITED_LINE\n";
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
        const bool isSummary =
            body.contains("You compress conversations into structured summaries");
        {
            std::scoped_lock lock(mutex);
            hitsMap[path] += 1;
            if (path == "/v1/e2e") {
                if (isSummary)
                    summaryMap[path].push_back(body);
                else
                    mainMap[path].push_back(body);
            }
        }
        if (path == "/v1/empty") {
            sendSse(fd, textStream(""));
            return;
        }
        if (path == "/v1/404") {
            sendJson(fd, 404, R"({"error":{"code":"not_found","message":"no such model"}})");
            return;
        }
        if (path == "/v1/e2e") {
            if (isSummary) {
                sendSse(fd, textStream("E2E_SUMMARY"));
                return;
            }
            if (body.contains("after compact")) {
                sendSse(fd, textStream("after compact reply"));
                return;
            }
            if (body.contains("STEER_MARKER")) {
                sendSse(fd, textStream("e2e multi done"));
                return;
            }
            if (body.contains("call_read")) {
                const std::string patch = editPatchFromBody(body);
                sendSse(fd, toolUseStream("call_edit", "Edit", objectOf({{"input", Json(patch)}})));
                return;
            }
            if (body.contains("e2e prompt")) {
                sendSse(fd, toolUseStream("call_read", "Read",
                                          objectOf({{"path", Json("hello.txt")}})));
                return;
            }
            sendSse(fd, textStream("unexpected e2e request"));
            return;
        }
        sendJson(fd, 404, R"({"error":{"code":"not_found"}})");
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::mutex mutex;
    std::map<std::string, int> hitsMap;
    std::map<std::string, std::vector<std::string>> mainMap;
    std::map<std::string, std::vector<std::string>> summaryMap;
};

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
            "extensions" / "dist" / "manifest.json")
        .string();
}

static std::unique_ptr<Host> makeHost(const std::string &root) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "e2e.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static std::string createIdleSession(const std::string &root, const std::string &cwd,
                                     const std::string &approvalMode) {
    auto host = makeHost(root);
    if (!host) return "";
    auto created = host->submit(CommandEnvelope{1, "createSession",
                                                objectOf({{"cwd", Json(cwd)},
                                                          {"title", Json("E2E Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")},
                                                          {"approvalMode", Json(approvalMode)}})});
    if (!created) {
        check(false, "e2e.create_session");
        return "";
    }
    std::string sessionId = created->find("sessionId")->asString();
    check(host->shutdown().has_value(), "e2e.setup_shutdown");
    return sessionId;
}

static void writeConfig(const std::string &root, const std::string &sessionId,
                        const std::string &url) {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) {
        check(false, "e2e.open_config");
        return;
    }
    auto committed = session->commit(
        {Op{DocOp{"x.generation.llm", 1,
                  objectOf({{"url", Json(url)}, {"wire", Json("anthropic-messages")}})}},
         Op{DocOp{"x.compaction", 1, objectOf({{"autoCompactThreshold", Json(100000000)}})}}});
    check(committed.has_value(), "e2e.write_config");
}

struct GateInfo {
    bool found = false;
    std::string key;
    std::string tool;
};

static Json docOf(const thinking::kernel::SessionState &state, const std::string &name) {
    const auto it = state.docs.find(name);
    return it == state.docs.end() ? Json(nullptr) : it->second.value;
}

static GateInfo pollGate(const std::string &root, const std::string &sessionId,
                         std::chrono::milliseconds timeout) {
    GateInfo gate;
    SessionStore store(root);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const Json live = docOf(ro->state(), "live");
            const Json *raw = live.isObject() ? live.find("pendingGate") : nullptr;
            if (raw != nullptr && raw->isObject()) {
                const Json *key = raw->find("key");
                const Json *tool = raw->find("tool");
                if (key != nullptr && key->isString() && !key->asString().empty()) {
                    gate.found = true;
                    gate.key = key->asString();
                    gate.tool = tool != nullptr && tool->isString() ? tool->asString() : "";
                    return gate;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return gate;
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

static bool pollRunFailure(Host &host, const std::string &root, const std::string &sessionId,
                           std::string &failureOut, std::chrono::milliseconds timeout) {
    SessionStore store(root);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(64, 10);
        if (!events) return false;
        auto ro = store.openReadOnly(sessionId);
        if (!ro) continue;
        const Json live = docOf(ro->state(), "live");
        if (!live.isObject()) continue;
        const Json *status = live.find("status");
        const Json *failure = live.find("runFailure");
        if (status != nullptr && status->isString() && status->asString() == "idle" &&
            failure != nullptr && failure->isString() && !failure->asString().empty()) {
            failureOut = failure->asString();
            return true;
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

static std::string lastAssistantText(const thinking::kernel::SessionState &state) {
    const auto assistants = entriesByKind(state, "assistant");
    if (assistants.empty()) return "";
    const Json *content = assistants.back().find("message")->find("content");
    if (content == nullptr || !content->isArray()) return "";
    std::string text;
    for (const auto &block : content->asArray()) {
        if (block.find("type") != nullptr && block.find("type")->asString() == "text" &&
            block.find("text") != nullptr) {
            text += block.find("text")->asString();
        }
    }
    return text;
}

static bool hasToolResultFor(const thinking::kernel::SessionState &state, const std::string &callId,
                             bool &isErrorOut, std::string &contentOut) {
    for (const auto &entry : entriesByKind(state, "tool_result")) {
        const Json *id = entry.find("toolUseId");
        if (id == nullptr || !id->isString() || id->asString() != callId) continue;
        const Json *isError = entry.find("isError");
        isErrorOut = isError != nullptr && isError->isBool() && isError->asBool();
        const Json *content = entry.find("content");
        if (content != nullptr) {
            contentOut =
                content->isString() ? content->asString() : thinking::kernel::canonical(*content);
        }
        return true;
    }
    return false;
}

static std::vector<const RecipeRecord *> sortedRecipes(
    const thinking::kernel::SessionState &state) {
    std::vector<const RecipeRecord *> out;
    for (const auto &[id, recipe] : state.recipes) {
        (void)id;
        out.push_back(&recipe);
    }
    std::ranges::sort(out,
                      [](const RecipeRecord *a, const RecipeRecord *b) { return a->seq < b->seq; });
    return out;
}

static bool recipesMatchBodies(const thinking::kernel::SessionState &state,
                               const std::vector<std::string> &bodies) {
    const auto recipes = sortedRecipes(state);
    if (recipes.size() != bodies.size()) return false;
    for (std::size_t i = 0; i < recipes.size(); ++i) {
        if (recipes[i]->bodyHash.empty() || recipes[i]->bodyHash != xxh3_hex(bodies[i])) {
            return false;
        }
    }
    return true;
}

static void testMultiTurnToolApprovalSteerCompaction(MockSseServer &server, const std::string &root,
                                                     const std::string &work) {
    const std::string sessionId = createIdleSession(root, work, "ask");
    if (sessionId.empty()) return;
    writeConfig(root, sessionId, server.url("/v1/e2e"));
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "e2e.multi.open_view");
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("e2e prompt")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value(), "e2e.multi.send_input");

    const GateInfo gate = pollGate(root, sessionId, thinking::test::scaledTimeout(8000));
    check(gate.found && gate.tool == "Edit" && !gate.key.empty(), "e2e.multi.edit_approval_gate");
    {
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        const auto bodies = server.mainBodies("/v1/e2e");
        check(bodies.size() == 2 && !bodies[0].contains("call_read") &&
                  bodies[1].contains("call_read") && bodies[1].contains("hello-e2e"),
              "e2e.multi.read_result_in_request2");
        const auto raw = thinking::kernel::readWholeFile(work + "/hello.txt");
        check(raw.has_value() && raw->contains("second-line") && !raw->contains("EDITED_LINE"),
              "e2e.multi.edit_not_run_before_approval");
        check(ro.has_value() && docOf(ro->state(), "live").isObject() &&
                  docOf(ro->state(), "live").find("pendingGate") != nullptr,
              "e2e.multi.live_pending_gate");
    }

    auto steer = host->submit(CommandEnvelope{4, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("STEER_MARKER")},
                                                        {"mode", Json("steer")}})});
    check(steer.has_value() && steer->find("queued") != nullptr && steer->find("queued")->asBool(),
          "e2e.multi.steer_queued_while_waiting");

    auto approved = host->submit(CommandEnvelope{
        5, "approval",
        objectOf(
            {{"session", Json(sessionId)}, {"key", Json(gate.key)}, {"decision", Json("allow")}})});
    check(approved.has_value() && approved->find("ok") != nullptr && approved->find("ok")->asBool(),
          "e2e.multi.approval_allow");
    check(pollLiveIdle(*host, thinking::test::scaledTimeout(12000)), "e2e.multi.idle_after_edit");
    {
        const auto bodies = server.mainBodies("/v1/e2e");
        check(bodies.size() == 3 && bodies[2].contains("STEER_MARKER") &&
                  bodies[2].contains("call_edit") && bodies[2].contains("tool_result"),
              "e2e.multi.request3_has_tool_result_and_steer");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        check(ro.has_value(), "e2e.multi.reopen");
        if (ro) {
            const auto &state = ro->state();
            const auto raw = thinking::kernel::readWholeFile(work + "/hello.txt");
            check(raw.has_value() && raw->contains("EDITED_LINE") && !raw->contains("second-line"),
                  "e2e.multi.edit_applied_after_approval");
            bool editError = true;
            std::string editContent;
            check(hasToolResultFor(state, "call_edit", editError, editContent) && !editError,
                  "e2e.multi.edit_tool_result_ok");
            const auto users = entriesByKind(state, "user");
            std::vector<std::string> userTexts;
            for (const auto &user : users) {
                const Json *content = user.find("message")->find("content");
                if (content != nullptr && content->isString())
                    userTexts.push_back(content->asString());
            }
            check(userTexts.size() == 2 && userTexts[0] == "e2e prompt" &&
                      userTexts[1] == "STEER_MARKER",
                  "e2e.multi.user_entry_order");
            const Json inbox = docOf(state, "inbox");
            bool allDelivered = inbox.isArray() && inbox.asArray().size() == 2;
            if (allDelivered) {
                for (const auto &item : inbox.asArray()) {
                    if (item.find("state") == nullptr ||
                        item.find("state")->asString() != "delivered") {
                        allDelivered = false;
                    }
                }
            }
            check(allDelivered, "e2e.multi.inbox_delivered");
            check(lastAssistantText(state) == "e2e multi done", "e2e.multi.assistant_text");
            const Json live = docOf(state, "live");
            check(live.isObject() && live.find("status")->asString() == "idle" &&
                      live.find("runId")->isNull() &&
                      (live.find("runFailure") == nullptr || live.find("runFailure")->isNull()),
                  "e2e.multi.live_idle_no_failure");
            check(recipesMatchBodies(state, bodies), "e2e.multi.recipe_hashes_match_bodies");
            bool allTasksDone = true;
            for (const auto &[id, task] : state.tasks) {
                (void)id;
                if (task.status != "done") allTasksDone = false;
            }
            check(allTasksDone, "e2e.multi.all_tasks_done");
        }
    }

    auto compact =
        host->submit(CommandEnvelope{6, "compact", objectOf({{"session", Json(sessionId)}})});
    check(compact.has_value() && compact->find("taskId") != nullptr &&
              compact->find("taskId")->isString(),
          "e2e.multi.compact_command");
    const std::string compactTaskId =
        compact && compact->find("taskId") != nullptr ? compact->find("taskId")->asString() : "";
    bool compactDone = false;
    {
        SessionStore store(root);
        const auto deadline =
            std::chrono::steady_clock::now() + thinking::test::scaledTimeout(6000);
        while (std::chrono::steady_clock::now() < deadline) {
            auto events = host->poll(64, 10);
            if (!events) break;
            auto ro = store.openReadOnly(sessionId);
            if (ro) {
                const auto it = ro->state().tasks.find(compactTaskId);
                if (it != ro->state().tasks.end() && it->second.status == "done") {
                    compactDone = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    check(compactDone, "e2e.multi.compact_task_done");
    {
        const auto summaries = server.summaryBodies("/v1/e2e");
        check(summaries.size() == 1 &&
                  summaries[0].contains("You compress conversations into structured summaries") &&
                  summaries[0].contains("You are compacting a conversation"),
              "e2e.multi.compaction_summary_request");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto compactions = entriesByKind(ro->state(), "compaction");
            check(compactions.size() == 1 && compactions[0].find("summary") != nullptr &&
                      compactions[0].find("summary")->asString() == "E2E_SUMMARY",
                  "e2e.multi.compaction_entry_written");
        }
    }

    auto after = host->submit(CommandEnvelope{7, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("after compact")},
                                                        {"mode", Json("prompt")}})});
    check(after.has_value(), "e2e.multi.after_compact_send");
    check(pollLiveIdle(*host, thinking::test::scaledTimeout(12000)),
          "e2e.multi.after_compact_idle");
    {
        const auto bodies = server.mainBodies("/v1/e2e");
        check(bodies.size() == 4 && bodies[3].contains("after compact"),
              "e2e.multi.request4_after_compaction");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        check(ro.has_value(), "e2e.multi.reopen2");
        if (ro) {
            check(lastAssistantText(ro->state()) == "after compact reply",
                  "e2e.multi.after_compact_assistant");
            check(recipesMatchBodies(ro->state(), bodies), "e2e.multi.after_compact_recipe_hashes");
        }
    }
    check(host->shutdown().has_value(), "e2e.multi.shutdown");
}

static void testRunFailureEnums(MockSseServer &server, const std::string &root,
                                const std::string &work) {
    // nothing_to_answer：模型空应答。
    {
        const std::string sessionId = createIdleSession(root, work, "auto");
        if (sessionId.empty()) return;
        writeConfig(root, sessionId, server.url("/v1/empty"));
        auto host = makeHost(root);
        if (!host) return;
        check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
                  .has_value(),
              "e2e.empty.open_view");
        auto input = host->submit(CommandEnvelope{3, "sendInput",
                                                  objectOf({{"session", Json(sessionId)},
                                                            {"text", Json("empty prompt")},
                                                            {"mode", Json("prompt")}})});
        check(input.has_value(), "e2e.empty.send_input");
        std::string failure;
        check(pollRunFailure(*host, root, sessionId, failure, thinking::test::scaledTimeout(6000)),
              "e2e.empty.run_failure_present");
        check(failure == "nothing_to_answer", "e2e.empty.run_failure_nothing_to_answer");
        check(server.hits("/v1/empty") == 1, "e2e.empty.single_request");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            check(lastAssistantText(ro->state()).empty(), "e2e.empty.no_text");
            bool failedTask = false;
            for (const auto &[id, task] : ro->state().tasks) {
                (void)id;
                if (task.name == "generation" && task.status == "failed" &&
                    task.error.contains("nothing_to_answer")) {
                    failedTask = true;
                }
            }
            check(failedTask, "e2e.empty.generation_failed_nothing_to_answer");
        }
        check(host->shutdown().has_value(), "e2e.empty.shutdown");
    }
    // no_model：HTTP 404。
    {
        const std::string sessionId = createIdleSession(root, work, "auto");
        if (sessionId.empty()) return;
        writeConfig(root, sessionId, server.url("/v1/404"));
        auto host = makeHost(root);
        if (!host) return;
        check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
                  .has_value(),
              "e2e.nomodel.open_view");
        auto input = host->submit(CommandEnvelope{3, "sendInput",
                                                  objectOf({{"session", Json(sessionId)},
                                                            {"text", Json("missing model")},
                                                            {"mode", Json("prompt")}})});
        check(input.has_value(), "e2e.nomodel.send_input");
        std::string failure;
        check(pollRunFailure(*host, root, sessionId, failure, thinking::test::scaledTimeout(6000)),
              "e2e.nomodel.run_failure_present");
        check(failure == "no_model", "e2e.nomodel.run_failure_no_model");
        check(server.hits("/v1/404") == 1, "e2e.nomodel.single_request");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            check(entriesByKind(ro->state(), "assistant").empty(),
                  "e2e.nomodel.no_assistant_entry");
        }
        check(host->shutdown().has_value(), "e2e.nomodel.shutdown");
    }
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-e2e-agent-test";
    std::filesystem::remove_all(base);
    const std::string work = base.string() + "/work";
    const std::string root = base.string() + "/sessions";
    std::filesystem::create_directories(work);
    check(thinking::kernel::writeAtomicFile(work + "/hello.txt", "hello-e2e\nsecond-line\n")
              .has_value(),
          "e2e.setup.hello_file");
    MockSseServer server;
    testMultiTurnToolApprovalSteerCompaction(server, root, work);
    testRunFailureEnums(server, root, work);
    check(server.hits("/v1/e2e") == 5, "e2e.server.total_e2e_requests");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
