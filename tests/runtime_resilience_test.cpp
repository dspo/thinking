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
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "support/timeout.h"
#include "thinking/host.h"
#include "thinking/session.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::SessionStore;
using thinking::kernel::DocOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;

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

static std::string streamErrorAfterDelta() {
    return sseEvent(
               "message_start",
               R"({"type":"message_start","message":{"id":"msg_stream","model":"mock-model","usage":{"input_tokens":5,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
           sseEvent(
               "content_block_start",
               R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})") +
           sseEvent(
               "content_block_delta",
               R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"partial "}})") +
           sseEvent(
               "error",
               R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})");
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
              "resilience.mock.bind");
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

    int summaryHits(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = summaryHitsMap.find(path);
        return it == summaryHitsMap.end() ? 0 : it->second;
    }

    int mainHits(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = mainHitsMap.find(path);
        return it == mainHitsMap.end() ? 0 : it->second;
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

    static void sendJson(int fd, int status, const std::string &statusText,
                         const std::string &body) {
        sendAll(fd, "HTTP/1.1 " + std::to_string(status) + " " + statusText +
                        "\r\nContent-Type: application/json\r\nContent-Length: " +
                        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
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
        std::size_t hit = 0;
        {
            std::scoped_lock lock(mutex);
            auto &list = bodiesMap[path];
            list.push_back(body);
            hit = list.size();
            hitsMap[path] += 1;
            if (isSummary)
                summaryHitsMap[path] += 1;
            else
                mainHitsMap[path] += 1;
        }
        if (path == "/v1/retry") {
            if (hit <= 2) {
                sendJson(fd, 503, "Service Unavailable",
                         R"({"error":{"code":"server_error","message":"busy"}})");
            } else {
                sendAll(fd,
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: "
                        "close\r\n\r\n");
                const std::string stream = textStream("recovered after retries");
                for (std::size_t pos = 0; pos < stream.size(); pos += 41) {
                    sendAll(fd, stream.substr(pos, 41));
                }
            }
            return;
        }
        if (path == "/v1/retrycap") {
            sendJson(fd, 503, "Service Unavailable",
                     R"({"error":{"code":"server_error","message":"always busy"}})");
            return;
        }
        if (path == "/v1/fatal") {
            sendJson(fd, 400, "Bad Request",
                     R"({"error":{"code":"invalid_api_key","message":"bad key"}})");
            return;
        }
        if (path == "/v1/streamed") {
            sendAll(
                fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
            const std::string stream = streamErrorAfterDelta();
            sendAll(fd, stream);
            return;
        }
        if (path == "/v1/overflow") {
            if (isSummary) {
                sendAll(fd,
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: "
                        "close\r\n\r\n");
                sendAll(fd, textStream("SUMMARY"));
            } else if (hit == 1) {
                sendJson(fd, 400, "Bad Request",
                         R"({"error":{"code":"context_length_exceeded","message":"too long"}})");
            } else {
                sendAll(fd,
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: "
                        "close\r\n\r\n");
                sendAll(fd, textStream("overflow recovered"));
            }
            return;
        }
        if (path == "/v1/overflowfail") {
            if (isSummary) {
                sendJson(fd, 500, "Internal Server Error",
                         R"({"error":{"code":"server_error","message":"summary failed"}})");
            } else {
                sendJson(fd, 400, "Bad Request",
                         R"({"error":{"code":"context_length_exceeded","message":"too long"}})");
            }
            return;
        }
        if (path == "/v1/auth") {
            if (hit == 1) {
                sendJson(fd, 401, "Unauthorized",
                         R"({"error":{"code":"invalid_api_key","message":"expired"}})");
            } else {
                sendAll(fd,
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: "
                        "close\r\n\r\n");
                sendAll(fd, textStream("after refresh"));
            }
            return;
        }
        if (path == "/v1/authfail") {
            sendJson(fd, 401, "Unauthorized",
                     R"({"error":{"code":"invalid_api_key","message":"still expired"}})");
            return;
        }
        sendJson(fd, 404, "Not Found", R"({"error":{"code":"not_found_error"}})");
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::mutex mutex;
    std::map<std::string, int> hitsMap;
    std::map<std::string, int> summaryHitsMap;
    std::map<std::string, int> mainHitsMap;
    std::map<std::string, std::vector<std::string>> bodiesMap;
};

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

static std::unique_ptr<Host> makeHost(const std::string &root) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "resilience.host_create");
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
                                                          {"title", Json("Resilience Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")},
                                                          {"approvalMode", Json("auto")}})});
    if (!created) {
        check(false, "resilience.create_session");
        return "";
    }
    const std::string sessionId = created->find("sessionId")->asString();
    check(host->shutdown().has_value(), "resilience.setup_shutdown");
    return sessionId;
}

static void writeConfig(const std::string &root, const std::string &sessionId,
                        const std::string &url, const std::string &provider = "mock") {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) {
        check(false, "resilience.open_config");
        return;
    }
    Json extra = objectOf({{"url", Json(url)}, {"wire", Json("anthropic-messages")}});
    if (provider != "mock") extra.asObject().emplace("provider", Json(provider));
    auto committed = session->commit(
        {Op{DocOp{"x.generation.llm", 1, std::move(extra)}},
         Op{DocOp{"x.compaction", 1, objectOf({{"autoCompactThreshold", Json(1000000)}})}}});
    check(committed.has_value(), "resilience.write_config");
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

static std::string lastAssistantText(const thinking::kernel::SessionState &state) {
    const auto assistants = entriesByKind(state, "assistant");
    if (assistants.empty()) return "";
    const Json *content = assistants.back().find("message")->find("content");
    if (content == nullptr || !content->isArray()) return "";
    std::string text;
    for (const auto &block : content->asArray()) {
        if (block.find("type") != nullptr && block.find("type")->asString() == "text") {
            text += block.find("text")->asString();
        }
    }
    return text;
}

static bool hasTaskError(const thinking::kernel::SessionState &state, const std::string &name,
                         const std::string &errorContains) {
    return std::ranges::any_of(state.tasks, [&name, &errorContains](const auto &item) {
        const auto &task = item.second;
        return task.name == name && task.status == "failed" && task.error.contains(errorContains);
    });
}

static bool hasObservedEvent(const std::string &type, const std::string &field,
                             const std::string &value) {
    return std::ranges::any_of(gObservedEvents, [&](const Json &event) {
        if (event.find("name") == nullptr || !event.find("name")->isString() ||
            event.find("name")->asString() != type) {
            return false;
        }
        const Json *data = event.find("payload");
        return data != nullptr && data->isObject() && data->find(field) != nullptr &&
               data->find(field)->isString() && data->find(field)->asString() == value;
    });
}

static std::string runOne(const std::string &tag, MockSseServer &server, const std::string &path,
                          const std::string &provider = "mock",
                          const std::string &title = "Resilience") {
    const auto base = std::filesystem::temp_directory_path() / ("thinking-resilience-" + tag);
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    std::string sessionId = createIdleSession(root, work);
    if (sessionId.empty()) return "";
    writeConfig(root, sessionId, server.url(path), provider);
    auto host = makeHost(root);
    if (!host) return "";
    gObservedEvents.clear();
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          (tag + ".open_view").c_str());
    auto input = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf({{"session", Json(sessionId)}, {"text", Json(title)}, {"mode", Json("prompt")}})});
    check(input.has_value(), (tag + ".send_input").c_str());
    check(pollLiveIdle(*host, thinking::test::scaledTimeout(12000)), (tag + ".idle").c_str());
    check(host->shutdown().has_value(), (tag + ".shutdown").c_str());
    return sessionId;
}

int main() {
    ::setenv("THINKING_VIRTUAL_TIME", "1", 1);
    MockSseServer server;
    {
        const std::string sessionId = runOne("retry", server, "/v1/retry");
        check(server.hits("/v1/retry") == 3, "resilience.retry.three_requests");
        const auto bodies = server.bodies("/v1/retry");
        check(bodies.size() == 3 && bodies[0] == bodies[1] && bodies[1] == bodies[2],
              "resilience.retry.same_body_bytes");
        std::filesystem::path root =
            std::filesystem::temp_directory_path() / "thinking-resilience-retry" / "sessions";
        auto ro = SessionStore(root.string()).openReadOnly(sessionId);
        if (ro) {
            const auto &state = ro->state();
            check(lastAssistantText(state) == "recovered after retries",
                  "resilience.retry.final_assistant");
            const Json live = docOf(state, "live");
            const Json *res = live.isObject() ? live.find("resilience") : nullptr;
            check(live.isObject() && live.find("status")->asString() == "idle" &&
                      live.find("runId")->isNull() && res != nullptr &&
                      res->find("attempts") != nullptr && res->find("attempts")->asInt() == 0,
                  "resilience.retry.resilience_reset");
        }
    }
    {
        const std::string sessionId = runOne("retrycap", server, "/v1/retrycap");
        check(server.hits("/v1/retrycap") == 6, "resilience.retrycap.max_retries_five");
        std::filesystem::path root =
            std::filesystem::temp_directory_path() / "thinking-resilience-retrycap" / "sessions";
        auto ro = SessionStore(root.string()).openReadOnly(sessionId);
        if (ro) {
            const auto &state = ro->state();
            check(entriesByKind(state, "assistant").empty(), "resilience.retrycap.no_assistant");
            check(hasTaskError(state, "generation", "HTTP 503"), "resilience.retrycap.task_failed");
            const Json live = docOf(state, "live");
            const Json *res = live.isObject() ? live.find("resilience") : nullptr;
            check(live.isObject() && live.find("runFailure")->asString() == "model_error" &&
                      res != nullptr && res->find("attempts")->asInt() == 5,
                  "resilience.retrycap.run_failure_attempts_five");
        }
    }
    {
        const std::string sessionId = runOne("fatal", server, "/v1/fatal");
        check(server.hits("/v1/fatal") == 1, "resilience.fatal.no_retry");
        std::filesystem::path root =
            std::filesystem::temp_directory_path() / "thinking-resilience-fatal" / "sessions";
        auto ro = SessionStore(root.string()).openReadOnly(sessionId);
        if (ro) {
            const auto &state = ro->state();
            check(hasTaskError(state, "generation", "HTTP 400"), "resilience.fatal.task_failed");
            check(entriesByKind(state, "assistant").empty(), "resilience.fatal.no_assistant");
        }
    }
    {
        const std::string sessionId = runOne("streamed", server, "/v1/streamed");
        check(server.hits("/v1/streamed") == 1, "resilience.streamed.no_retry");
        std::filesystem::path root =
            std::filesystem::temp_directory_path() / "thinking-resilience-streamed" / "sessions";
        auto ro = SessionStore(root.string()).openReadOnly(sessionId);
        if (ro) {
            const auto &state = ro->state();
            check(hasTaskError(state, "generation", "STREAMED_OUTPUT_NOT_RETRIED"),
                  "resilience.streamed.error_prefix");
            check(hasObservedEvent("retry_suppressed", "reason", "streamed_output"),
                  "resilience.streamed.retry_suppressed_event");
            check(entriesByKind(state, "assistant").empty(),
                  "resilience.streamed.partial_not_persisted");
            const Json live = docOf(state, "live");
            check(live.isObject() && live.find("runFailure")->asString() == "model_error",
                  "resilience.streamed.run_failure_model_error");
        }
    }
    {
        const std::string sessionId = runOne("overflow", server, "/v1/overflow");
        check(server.summaryHits("/v1/overflow") == 1 && server.mainHits("/v1/overflow") == 2,
              "resilience.overflow.compact_then_retry");
        std::filesystem::path root =
            std::filesystem::temp_directory_path() / "thinking-resilience-overflow" / "sessions";
        auto ro = SessionStore(root.string()).openReadOnly(sessionId);
        if (ro) {
            const auto &state = ro->state();
            check(entriesByKind(state, "compaction").size() == 1,
                  "resilience.overflow.compaction_entry");
            check(lastAssistantText(state) == "overflow recovered",
                  "resilience.overflow.assistant_after_retry");
            bool allDone = true;
            for (const auto &[id, task] : state.tasks) {
                (void)id;
                if (task.status != "done") allDone = false;
            }
            check(allDone, "resilience.overflow.tasks_done");
        }
    }
    {
        const std::string sessionId = runOne("overflowfail", server, "/v1/overflowfail");
        check(
            server.summaryHits("/v1/overflowfail") == 3 && server.mainHits("/v1/overflowfail") == 1,
            "resilience.overflowfail.three_summary_failures");
        std::filesystem::path root = std::filesystem::temp_directory_path() /
                                     "thinking-resilience-overflowfail" / "sessions";
        auto ro = SessionStore(root.string()).openReadOnly(sessionId);
        if (ro) {
            const auto &state = ro->state();
            check(hasTaskError(state, "generation", "overflow_compaction_failed"),
                  "resilience.overflowfail.task_failed");
            check(entriesByKind(state, "assistant").empty(),
                  "resilience.overflowfail.no_assistant");
            const Json live = docOf(state, "live");
            check(live.isObject() && live.find("runFailure")->asString() == "model_error",
                  "resilience.overflowfail.run_failure");
        }
    }
    {
        const std::string sessionId = runOne("auth", server, "/v1/auth", "opencode");
        check(server.hits("/v1/auth") == 2, "resilience.auth.retry_once_after_401");
        const auto bodies = server.bodies("/v1/auth");
        check(bodies.size() == 2 && bodies[0] == bodies[1], "resilience.auth.same_body_retry");
        std::filesystem::path root =
            std::filesystem::temp_directory_path() / "thinking-resilience-auth" / "sessions";
        auto ro = SessionStore(root.string()).openReadOnly(sessionId);
        if (ro) {
            const auto &state = ro->state();
            check(lastAssistantText(state) == "after refresh",
                  "resilience.auth.assistant_after_refresh");
            check(!hasObservedEvent("login", "state", "expired"),
                  "resilience.auth.no_expired_event_on_success");
        }
    }
    {
        const std::string sessionId = runOne("authfail", server, "/v1/authfail", "opencode");
        check(server.hits("/v1/authfail") == 2, "resilience.authfail.two_attempts_no_fallback");
        std::filesystem::path root =
            std::filesystem::temp_directory_path() / "thinking-resilience-authfail" / "sessions";
        auto ro = SessionStore(root.string()).openReadOnly(sessionId);
        if (ro) {
            const auto &state = ro->state();
            check(entriesByKind(state, "assistant").empty(), "resilience.authfail.no_assistant");
            check(hasObservedEvent("login", "state", "expired"),
                  "resilience.authfail.login_expired_event");
            const Json live = docOf(state, "live");
            check(live.isObject() && live.find("runFailure")->asString() == "model_error",
                  "resilience.authfail.run_failure");
            const auto bodies = server.bodies("/v1/authfail");
            check(bodies.size() == 2 && bodies[0] == bodies[1],
                  "resilience.authfail.no_fallback_same_body");
        }
    }
    std::filesystem::remove_all(std::filesystem::temp_directory_path() /
                                "thinking-resilience-retry");
    std::filesystem::remove_all(std::filesystem::temp_directory_path() /
                                "thinking-resilience-retrycap");
    std::filesystem::remove_all(std::filesystem::temp_directory_path() /
                                "thinking-resilience-fatal");
    std::filesystem::remove_all(std::filesystem::temp_directory_path() /
                                "thinking-resilience-streamed");
    std::filesystem::remove_all(std::filesystem::temp_directory_path() /
                                "thinking-resilience-overflow");
    std::filesystem::remove_all(std::filesystem::temp_directory_path() /
                                "thinking-resilience-overflowfail");
    std::filesystem::remove_all(std::filesystem::temp_directory_path() /
                                "thinking-resilience-auth");
    std::filesystem::remove_all(std::filesystem::temp_directory_path() /
                                "thinking-resilience-authfail");
    return g_fail == 0 ? 0 : 1;
}
