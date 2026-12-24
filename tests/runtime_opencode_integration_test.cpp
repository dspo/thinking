#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sqlite3.h>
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

#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/state/fold.h"
#include "runtime/boundary/ffi.h"
#include "support/timeout.h"
#include "thinking/host.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::canonical;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::SessionStore;
namespace kernel = thinking::kernel;

static int g_fail = 0;
static std::vector<Json> gObservedEvents;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string sseEvent(const std::string &event, const std::string &data) {
    return "event: " + event + "\ndata: " + data + "\n\n";
}

static std::string anthropicStream(const std::string &text) {
    return sseEvent(
               "message_start",
               R"({"type":"message_start","message":{"id":"msg_oc","model":"glm-5.2","usage":{"input_tokens":10,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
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
               R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":5}})") +
           sseEvent("message_stop", R"({"type":"message_stop"})");
}

static std::string anthropicToolUseStream(const std::string &callId, const std::string &name,
                                          const std::string &inputJson) {
    const std::size_t split = inputJson.size() / 2;
    const std::string first = inputJson.substr(0, split);
    const std::string second = inputJson.substr(split);
    auto escape = [](const std::string &text) {
        std::string out;
        for (const char c : text) {
            if (c == '\\' || c == '"') out.push_back('\\');
            out.push_back(c);
        }
        return out;
    };
    return sseEvent(
               "message_start",
               R"({"type":"message_start","message":{"id":"msg_tool","model":"glm-5.2","usage":{"input_tokens":8,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
           sseEvent(
               "content_block_start",
               std::string(
                   R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":")") +
                   callId + R"(","name":")" + name + R"(","input":{}}})") +
           sseEvent(
               "content_block_delta",
               std::string(
                   R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":")") +
                   escape(first) + R"("}})") +
           sseEvent(
               "content_block_delta",
               std::string(
                   R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":")") +
                   escape(second) + R"("}})") +
           sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
           sseEvent(
               "message_delta",
               R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":3}})") +
           sseEvent("message_stop", R"({"type":"message_stop"})");
}

struct RecordedRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;
    std::string body;
};

class MockOpenCodeServer {
public:
    MockOpenCodeServer() : listenFd(::socket(AF_INET, SOCK_STREAM, 0)) {
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
              "opencode.mock.bind");
        ::listen(listenFd, 16);
        socklen_t len = sizeof(addr);
        ::getsockname(listenFd, reinterpret_cast<sockaddr *>(&addr), &len);
        port = ntohs(addr.sin_port);
        thread = std::thread([this] { acceptLoop(); });
    }

    ~MockOpenCodeServer() {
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

    std::string baseUrl() const { return "http://127.0.0.1:" + std::to_string(port); }

    void setExpectedAuth(std::string token) {
        std::scoped_lock lock(mutex);
        expectedAuth = std::move(token);
        alwaysUnauthorized = false;
    }
    void setAlwaysUnauthorized(bool flag) {
        std::scoped_lock lock(mutex);
        alwaysUnauthorized = flag;
    }
    void reset() {
        std::scoped_lock lock(mutex);
        requests.clear();
        refreshCount = 0;
    }
    std::vector<RecordedRequest> requestsFor(const std::string &path) {
        std::scoped_lock lock(mutex);
        std::vector<RecordedRequest> out;
        for (const auto &r : requests) {
            if (r.path == path) out.push_back(r);
        }
        return out;
    }
    int refreshCalls() {
        std::scoped_lock lock(mutex);
        return refreshCount;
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

    static void sendJson(int fd, int status, const std::string &json) {
        sendAll(fd, "HTTP/1.1 " + std::to_string(status) +
                        " OK\r\nContent-Type: application/json\r\n"
                        "Content-Length: " +
                        std::to_string(json.size()) + "\r\nConnection: close\r\n\r\n" + json);
    }

    void acceptLoop() {
        while (!stop.load()) {
            pollfd pfd{listenFd, POLLIN, 0};
            if (::poll(&pfd, 1, 20) <= 0) continue;
            const int fd = ::accept(listenFd, nullptr, nullptr);
            if (fd < 0) continue;
            std::scoped_lock lock(clientsMutex);
            clients.emplace_back([this, fd] {
                handle(fd);
                ::close(fd);
            });
        }
    }

    void handle(int fd) {
        std::string buffer;
        char chunk[4096];
        while (!buffer.contains("\r\n\r\n")) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) return;
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        const std::size_t headerEnd = buffer.find("\r\n\r\n") + 4;
        const std::string headerText = buffer.substr(0, headerEnd);
        const std::size_t sp1 = headerText.find(' ');
        const std::size_t sp2 =
            sp1 == std::string::npos ? std::string::npos : headerText.find(' ', sp1 + 1);
        const std::string method = sp1 == std::string::npos ? "" : headerText.substr(0, sp1);
        std::string path = sp1 == std::string::npos || sp2 == std::string::npos
                               ? "/"
                               : headerText.substr(sp1 + 1, sp2 - sp1 - 1);
        const std::size_t query = path.find('?');
        if (query != std::string::npos) path = path.substr(0, query);
        std::map<std::string, std::string> headers;
        std::size_t lineStart = headerText.find("\r\n") + 2;
        while (lineStart < headerEnd - 2) {
            const std::size_t lineEnd = headerText.find("\r\n", lineStart);
            if (lineEnd == std::string::npos || lineEnd == lineStart) break;
            const std::string line = headerText.substr(lineStart, lineEnd - lineStart);
            const std::size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string key = line.substr(0, colon);
                for (char &c : key)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                std::string value = line.substr(colon + 1);
                while (!value.empty() && value.front() == ' ') value.erase(value.begin());
                headers[key] = value;
            }
            lineStart = lineEnd + 2;
        }
        std::size_t contentLength = 0;
        const auto cl = headers.find("content-length");
        if (cl != headers.end()) contentLength = static_cast<std::size_t>(std::stoull(cl->second));
        while (buffer.size() < headerEnd + contentLength) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        const std::string body =
            buffer.size() >= headerEnd ? buffer.substr(headerEnd, contentLength) : "";
        {
            std::scoped_lock lock(mutex);
            requests.push_back(RecordedRequest{method, path, headers, body});
        }

        if (path == "/auth/device/code" && method == "POST") {
            sendJson(
                fd, 200,
                R"({"device_code":"dev-code-1","user_code":"CODE-1234","verification_uri":"https://opencode.ai/device","verification_uri_complete":"https://opencode.ai/device?code=CODE-1234","expires_in":600,"interval":0.001})");
            return;
        }
        if (path == "/auth/device/token" && method == "POST") {
            auto parsed = kernel::parseJson(body);
            const Json *grant = parsed && parsed->isObject() ? parsed->find("grant_type") : nullptr;
            const std::string grantType = grant && grant->isString() ? grant->asString() : "";
            if (grantType == "refresh_token") {
                std::scoped_lock lock(mutex);
                ++refreshCount;
                sendJson(
                    fd, 200,
                    R"({"access_token":"tok-access-2","refresh_token":"tok-refresh-2","expires_in":3600})");
            } else {
                sendJson(
                    fd, 200,
                    R"({"access_token":"tok-access-1","refresh_token":"tok-refresh-1","expires_in":3600})");
            }
            return;
        }
        if (path == "/api/user" && method == "GET") {
            sendJson(fd, 200, R"({"id":"u-1","email":"dev@example.com"})");
            return;
        }
        if (path == "/api/orgs" && method == "GET") {
            sendJson(fd, 200, R"([{"id":"a-1","name":"Alpha"}])");
            return;
        }
        if (path == "/inference/go/v1/models" && method == "GET") {
            const Json model = objectOf(
                {{"id", Json("glm-5.2")},
                 {"name", Json("GLM 5.2")},
                 {"api",
                  Json(objectOf(
                      {{"messages",
                        Json(objectOf({{"base_url", Json(baseUrl() + "/anthropic/v1")}}))}}))},
                 {"limit", Json(objectOf({{"context", Json(200000)}, {"output", Json(8192)}}))},
                 {"capabilities",
                  Json(objectOf({{"tools", Json(objectOf({{"supported", Json(true)}}))},
                                 {"reasoning", Json(objectOf({{"supported", Json(true)}}))}}))},
                 {"modalities",
                  Json(objectOf({{"input", Json(Json::Array{Json("text"), Json("image")})},
                                 {"output", Json(Json::Array{Json("text")})}}))}});
            sendJson(fd, 200, canonical(Json(objectOf({{"data", Json(Json::Array{model})}}))));
            return;
        }
        if (path == "/zen/v1/models" && method == "GET") {
            const Json model = objectOf(
                {{"id", Json("zen-free")},
                 {"name", Json("Zen Free")},
                 {"api", Json(objectOf(
                             {{"chat-completions",
                               Json(objectOf({{"base_url", Json(baseUrl() + "/openai/v1")}}))}}))},
                 {"limit", Json(objectOf({{"context", Json(128000)}, {"output", Json(4096)}}))},
                 {"capabilities",
                  Json(objectOf({{"tools", Json(objectOf({{"supported", Json(true)}}))},
                                 {"reasoning", Json(objectOf({{"supported", Json(false)}}))}}))},
                 {"cost",
                  Json(objectOf(
                      {{"text",
                        Json(objectOf({{"input", Json(objectOf({{"price", Json(0)}}))}}))}}))}});
            sendJson(fd, 200, canonical(Json(objectOf({{"data", Json(Json::Array{model})}}))));
            return;
        }
        if (path == "/zen/go/v1/usage" && method == "GET") {
            sendJson(
                fd, 200,
                R"({"usage":{"rolling":{"status":"ok","percent":12},"weekly":{"percent":30}}})");
            return;
        }
        if (path == "/anthropic/v1/messages" && method == "POST") {
            std::string expected;
            bool always = false;
            {
                std::scoped_lock lock(mutex);
                expected = expectedAuth;
                always = alwaysUnauthorized;
            }
            const auto authIt = headers.find("authorization");
            const std::string auth = authIt == headers.end() ? "" : authIt->second;
            if (always || (!expected.empty() && auth != "Bearer " + expected)) {
                sendJson(
                    fd, 401,
                    R"({"error":{"type":"authentication_error","code":"invalid_api_key","message":"expired"}})");
                return;
            }
            sendAll(
                fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
            int toolResults = 0;
            for (std::size_t pos = body.find("tool_result"); pos != std::string::npos;
                 pos = body.find("tool_result", pos + 11)) {
                ++toolResults;
            }
            const bool toolLoopPending = body.contains("TOOL_LOOP_MARKER") && toolResults < 2;
            const std::string stream =
                toolLoopPending
                    ? anthropicToolUseStream(toolResults == 0 ? "call_ls_1" : "call_ls_2", "Ls",
                                             R"({"path":"."})")
                    : anthropicStream("opencode says hi");
            for (std::size_t pos = 0; pos < stream.size(); pos += 41) {
                sendAll(fd, stream.substr(pos, 41));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return;
        }
        sendJson(fd, 404, R"({"error":"not found"})");
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::mutex mutex;
    std::vector<RecordedRequest> requests;
    std::string expectedAuth;
    bool alwaysUnauthorized = false;
    int refreshCount = 0;
};

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

static std::unique_ptr<Host> makeHost(const std::string &root, const std::string &dbPath) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    options.clock = [] { return 1700000000000LL; };
    options.grantedStores["opencode"] = dbPath;
    auto host = Host::create(options);
    if (!host) {
        check(false, "opencode.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static std::string createSession(Host &host, const std::string &cwd, const std::string &model) {
    auto created = host.submit(CommandEnvelope{1, "createSession",
                                               objectOf({{"cwd", Json(cwd)},
                                                         {"title", Json("OpenCode Test")},
                                                         {"model", Json(model)},
                                                         {"provider", Json("opencode-go")},
                                                         {"approvalMode", Json("auto")}})});
    if (!created) {
        check(false, "opencode.create_session");
        return "";
    }
    return created->find("sessionId")->asString();
}

static void configureProviders(const std::string &root, const std::string &sessionId,
                               const std::string &baseUrl) {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) {
        check(false, "opencode.open_config");
        return;
    }
    auto committed = session->commit(
        {Op{thinking::kernel::DocOp{"x.providers", 1,
                                    objectOf({{"opencodeConsoleBase", Json(baseUrl)},
                                              {"opencodeGoBase", Json(baseUrl + "/inference/go")},
                                              {"opencodeZenBase", Json(baseUrl + "/zen")},
                                              {"opencodeAuthStore", Json("opencode")},
                                              {"opencodeAuthContent", Json("")},
                                              {"opencodeApiKey", Json("")}})}}});
    check(committed.has_value(), "opencode.write_providers");
}

static void recordObservedEvents(const std::vector<Json> &events) {
    for (const auto &event : events) {
        if (event.find("type") == nullptr || !event.find("type")->isString() ||
            event.find("type")->asString() != "event" || event.find("name") == nullptr) {
            continue;
        }
        gObservedEvents.push_back(
            objectOf({{"name", *event.find("name")},
                      {"payload", event.find("payload") != nullptr ? *event.find("payload")
                                                                   : Json(nullptr)}}));
    }
}

static void observeEvents(Host &host) {
    for (;;) {
        auto pending = host.poll(256, 0);
        if (!pending || pending->empty()) break;
        recordObservedEvents(*pending);
    }
}

static Json invoke(Host &host, uint32_t id, const std::string &sessionId,
                   const std::string &command, const Json &args) {
    auto result = host.submit(CommandEnvelope{
        id, "invoke",
        objectOf({{"session", Json(sessionId)}, {"command", Json(command)}, {"args", args}})});
    if (!result) {
        std::printf("invoke %s error: %s %s\n", command.c_str(), result.error().code.c_str(),
                    result.error().message.c_str());
        return Json(nullptr);
    }
    observeEvents(host);
    return *result;
}

static void drainEvents(Host &host) { observeEvents(host); }

static Json docOf(const thinking::kernel::SessionState &state, const std::string &name) {
    const auto it = state.docs.find(name);
    return it == state.docs.end() ? Json(nullptr) : it->second.value;
}

static std::vector<Json> customEvents(const std::string &type) {
    std::vector<Json> out;
    for (const auto &event : gObservedEvents) {
        if (event.find("name") != nullptr && event.find("name")->isString() &&
            event.find("name")->asString() == type) {
            out.push_back(event.find("payload") != nullptr ? *event.find("payload")
                                                           : Json(nullptr));
        }
    }
    return out;
}

static bool pollIdle(Host &host, const std::string &sessionId, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 20);
        if (!events) return false;
        recordObservedEvents(*events);
        for (const auto &event : *events) {
            if (event.find("type") == nullptr || event.find("type")->asString() != "view.commit") {
                continue;
            }
            if (event.find("session") == nullptr ||
                event.find("session")->asString() != sessionId) {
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

static std::string queryCredentialValue(const std::string &dbPath, const std::string &integration) {
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db != nullptr) sqlite3_close(db);
        return "";
    }
    sqlite3_stmt *stmt = nullptr;
    std::string value;
    const char *sql =
        "SELECT value FROM credential WHERE integration_id = ? ORDER BY active DESC, time_updated "
        "DESC, id DESC LIMIT 1";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, integration.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *text = sqlite3_column_text(stmt, 0);
            if (text != nullptr) value.assign(thinking::boundary::ffi::charsOf(text));
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return value;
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

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-opencode-it";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string root = baseStr + "/sessions";
    const std::string work = baseStr + "/work";
    const std::string dbPath = baseStr + "/opencode.db";
    std::filesystem::create_directories(work);
    MockOpenCodeServer server;
    auto host = makeHost(root, dbPath);
    if (!host) return 1;

    // 0) 无凭证/无目录缓存 → no_model。
    const std::string noCredSession = createSession(*host, work, "opencode-go/glm-5.2");
    if (noCredSession.empty()) return 1;
    configureProviders(root, noCredSession, server.baseUrl());
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(noCredSession)}})})
              .has_value(),
          "opencode.nocred.open_view");
    drainEvents(*host);
    auto noCredInput = host->submit(CommandEnvelope{3, "sendInput",
                                                    objectOf({{"session", Json(noCredSession)},
                                                              {"text", Json("hello")},
                                                              {"mode", Json("prompt")}})});
    check(noCredInput.has_value() &&
              pollIdle(*host, noCredSession, thinking::test::scaledTimeout(5000)),
          "opencode.nocred.idle");
    {
        SessionStore store(root);
        auto ro = store.openReadOnly(noCredSession);
        check(ro && docOf(ro->state(), "live").find("runFailure") != nullptr &&
                  docOf(ro->state(), "live").find("runFailure")->asString() == "no_model",
              "opencode.nocred.run_failure_no_model");
        check(server.requestsFor("/anthropic/v1/messages").empty(), "opencode.nocred.no_request");
    }

    // 1) invoke login（form 事件）+ login_select 全流程。
    const std::string sessionId = createSession(*host, work, "opencode-go/glm-5.2");
    if (sessionId.empty()) return 1;
    configureProviders(root, sessionId, server.baseUrl());
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "opencode.login.open_view");
    auto form = invoke(*host, 3, sessionId, "login", Json::object());
    check(form.isObject() && form.find("ok") != nullptr && form.find("ok")->asBool(),
          "opencode.invoke_login_ok");
    {
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto events = customEvents("login");
            check(!events.empty() && events.back().find("state") != nullptr &&
                      events.back().find("state")->asString() == "form" &&
                      events.back().find("providers") != nullptr &&
                      events.back().find("providers")->isArray() &&
                      events.back().find("providers")->asArray().size() == 2,
                  "opencode.login_form_event");
        }
    }
    server.reset();
    auto login =
        invoke(*host, 4, sessionId, "login_select", objectOf({{"provider", Json("opencode-go")}}));
    check(login.isObject() && login.find("ok") != nullptr && login.find("ok")->asBool(),
          "opencode.invoke_login_select_ok");
    SessionStore store(root);
    const std::string sessionDir = store.sessionPath(sessionId);
    {
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto loginEvents = customEvents("login");
            bool sawCode = false;
            bool sawSuccess = false;
            for (const auto &event : loginEvents) {
                if (event.find("state") == nullptr) continue;
                const std::string state = event.find("state")->asString();
                if (state == "code" && event.find("userCode") != nullptr &&
                    event.find("userCode")->asString() == "CODE-1234" &&
                    event.find("verificationUri") != nullptr) {
                    sawCode = true;
                }
                if (state == "success" && event.find("provider") != nullptr &&
                    event.find("provider")->asString() == "opencode-go" &&
                    event.find("email") != nullptr &&
                    event.find("email")->asString() == "dev@example.com") {
                    sawSuccess = true;
                }
            }
            check(sawCode && sawSuccess, "opencode.login_code_success_events");
            const auto modelEvents = customEvents("models");
            check(!modelEvents.empty() && modelEvents.back().find("ok") != nullptr &&
                      modelEvents.back().find("ok")->asBool() &&
                      modelEvents.back().find("items") != nullptr &&
                      modelEvents.back().find("items")->isArray() &&
                      modelEvents.back().find("items")->asArray()[0].find("provider")->asString() ==
                          "opencode-go" &&
                      modelEvents.back().find("items")->asArray()[0].find("hasKey")->asBool(),
                  "opencode.login_models_event");
            const auto usageEvents = customEvents("opencode_usage");
            check(!usageEvents.empty() && usageEvents.back().find("ok") != nullptr &&
                      usageEvents.back().find("ok")->asBool() &&
                      usageEvents.back().find("usage") != nullptr &&
                      usageEvents.back().find("usage")->find("rolling") != nullptr,
                  "opencode.login_usage_event");
            // 密钥材料绝不进事件/log。
            const std::string stateText = canonical(thinking::kernel::stateToJson(ro->state()));
            check(!stateText.contains("tok-access-1") && !stateText.contains("tok-refresh-1"),
                  "opencode.login_no_tokens_in_log");
        }
        check(std::filesystem::exists(sessionDir + "/opencode-models-cache.json"),
              "opencode.login_models_cache_written");
        const std::string cred = queryCredentialValue(dbPath, "opencode-go");
        auto parsedCred = kernel::parseJson(cred);
        check(parsedCred && parsedCred->isObject() &&
                  parsedCred->find("type")->asString() == "oauth" &&
                  parsedCred->find("access")->asString() == "tok-access-1" &&
                  parsedCred->find("metadata")->find("email")->asString() == "dev@example.com" &&
                  parsedCred->find("metadata")->find("orgName")->asString() == "Alpha",
              "opencode.login_credential_sqlite_oauth");
    }

    // 2) 路由消费：Bearer/x-opencode-session 头 + 401 强制刷新同 body 重试成功。
    server.reset();
    server.setExpectedAuth("tok-access-2");
    drainEvents(*host);
    auto input = host->submit(CommandEnvelope{5, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("hello opencode")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value() && pollIdle(*host, sessionId, thinking::test::scaledTimeout(8000)),
          "opencode.route.idle");
    const auto messages = server.requestsFor("/anthropic/v1/messages");
    check(messages.size() == 2 && server.refreshCalls() == 1,
          "opencode.route.401_refresh_retry_once");
    if (messages.size() == 2) {
        check(messages[0].headers.contains("authorization") &&
                  messages[0].headers.at("authorization") == "Bearer tok-access-1" &&
                  messages[1].headers.contains("authorization") &&
                  messages[1].headers.at("authorization") == "Bearer tok-access-2",
              "opencode.route.refreshed_bearer_header");
        check(messages[0].headers.contains("x-opencode-session") &&
                  messages[0].headers.at("x-opencode-session") ==
                      messages[1].headers.at("x-opencode-session") &&
                  messages[0].headers.at("x-opencode-session").size() == 32,
              "opencode.route.session_header_stable");
        check(messages[0].headers.contains("x-opencode-org-id") &&
                  messages[0].headers.at("x-opencode-org-id") == "a-1" &&
                  messages[1].headers.at("x-opencode-org-id") == "a-1",
              "opencode.route.workspace_org_header");
        check(messages[0].body == messages[1].body &&
                  messages[0].body.contains("\"model\":\"glm-5.2\"") &&
                  messages[0].body.contains("\"max_tokens\":8192"),
              "opencode.route.same_body_bytes");
        check(messages[0].body.contains("\"max_tokens\":8192"),
              "opencode.route.max_tokens_from_catalog");
    }
    {
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            check(lastAssistantText(ro->state()) == "opencode says hi",
                  "opencode.route.assistant_reply");
            const auto loginEvents = customEvents("login");
            bool expired = false;
            for (const auto &event : loginEvents) {
                if (event.find("state") != nullptr && event.find("state")->isString() &&
                    event.find("state")->asString() == "expired") {
                    expired = true;
                }
            }
            check(!expired, "opencode.route.no_expired_on_success");
        }
        const std::string cred = queryCredentialValue(dbPath, "opencode-go");
        auto parsedCred = kernel::parseJson(cred);
        check(parsedCred && parsedCred->isObject() &&
                  parsedCred->find("access")->asString() == "tok-access-2",
              "opencode.route.refreshed_token_persisted");
    }
    const std::size_t assistantCountBefore = [&]() {
        auto ro = store.openReadOnly(sessionId);
        if (!ro) return std::size_t{0};
        std::size_t count = 0;
        for (const auto &id : ro->state().entryOrder) {
            const auto it = ro->state().entries.find(id);
            if (it != ro->state().entries.end() && it->second.kind == "assistant") ++count;
        }
        return count;
    }();

    // 3) 401 即使强制刷新仍 401 → login expired 事件、model_error、不降级。
    server.reset();
    server.setAlwaysUnauthorized(true);
    drainEvents(*host);
    auto failInput = host->submit(CommandEnvelope{6, "sendInput",
                                                  objectOf({{"session", Json(sessionId)},
                                                            {"text", Json("unauthorized run")},
                                                            {"mode", Json("prompt")}})});
    check(failInput.has_value() && pollIdle(*host, sessionId, thinking::test::scaledTimeout(8000)),
          "opencode.authfail.idle");
    const auto failMessages = server.requestsFor("/anthropic/v1/messages");
    check(failMessages.size() == 2 && server.refreshCalls() == 1,
          "opencode.authfail.two_requests_no_fallback");
    {
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto loginEvents = customEvents("login");
            bool expired = false;
            for (const auto &event : loginEvents) {
                if (event.find("state") != nullptr && event.find("state")->isString() &&
                    event.find("state")->asString() == "expired") {
                    expired = true;
                }
            }
            check(expired, "opencode.authfail.login_expired_event");
            check(docOf(ro->state(), "live").find("runFailure") != nullptr &&
                      docOf(ro->state(), "live").find("runFailure")->asString() == "model_error",
                  "opencode.authfail.run_failure");
            std::size_t count = 0;
            for (const auto &id : ro->state().entryOrder) {
                const auto it = ro->state().entries.find(id);
                if (it != ro->state().entries.end() && it->second.kind == "assistant") ++count;
            }
            check(count == assistantCountBefore, "opencode.authfail.no_assistant");
        }
    }

    // 4) login_api_key：保存 API key + success 事件 + 目录/用量刷新。
    const std::string keySession = createSession(*host, work, "opencode-go/glm-5.2");
    if (!keySession.empty()) {
        configureProviders(root, keySession, server.baseUrl());
        check(
            host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(keySession)}})})
                .has_value(),
            "opencode.apikey.open_view");
        server.reset();
        server.setExpectedAuth("manual-key");
        auto keyLogin =
            invoke(*host, 3, keySession, "login_api_key",
                   objectOf({{"provider", Json("opencode-go")}, {"apiKey", Json("manual-key")}}));
        check(
            keyLogin.isObject() && keyLogin.find("ok") != nullptr && keyLogin.find("ok")->asBool(),
            "opencode.apikey.invoke_ok");
        auto ro = store.openReadOnly(keySession);
        if (ro) {
            const auto loginEvents = customEvents("login");
            bool success = false;
            for (const auto &event : loginEvents) {
                if (event.find("state") != nullptr && event.find("state")->isString() &&
                    event.find("state")->asString() == "success") {
                    success = true;
                }
            }
            check(success, "opencode.apikey.success_event");
            const auto modelEvents = customEvents("models");
            check(!modelEvents.empty() && modelEvents.back().find("ok")->asBool(),
                  "opencode.apikey.models_event");
            const auto usageEvents = customEvents("opencode_usage");
            check(!usageEvents.empty() && usageEvents.back().find("ok")->asBool(),
                  "opencode.apikey.usage_event");
        }
        const std::string cred = queryCredentialValue(dbPath, "opencode-go");
        auto parsedCred = kernel::parseJson(cred);
        check(parsedCred && parsedCred->isObject() &&
                  parsedCred->find("type")->asString() == "key" &&
                  parsedCred->find("key")->asString() == "manual-key",
              "opencode.apikey.sqlite_key");
        auto cancel = invoke(*host, 4, keySession, "login_cancel", Json::object());
        check(cancel.isObject() && cancel.find("ok") != nullptr && cancel.find("ok")->asBool(),
              "opencode.invoke_login_cancel_ok");
    }

    // 5) 路由模型 + 工具轮次后继续 prepare/request：不得因 effectBase 回退复用旧
    //    prepare journal（例如把 AGENTS 文本当作 catalog 读取）而误报 no_model。
    server.setAlwaysUnauthorized(false);
    server.setExpectedAuth("manual-key");
    server.reset();
    {
        const std::string markerPath = work + "/tool-loop-marker.txt";
        const auto markerWritten = thinking::kernel::writeAtomicFile(markerPath, "marker\n");
        check(markerWritten.has_value(), "opencode.toolloop.marker_written");
    }
    const std::string toolSession = createSession(*host, work, "opencode-go/glm-5.2");
    if (!toolSession.empty()) {
        configureProviders(root, toolSession, server.baseUrl());
        auto toolCatalog = invoke(*host, 2, toolSession, "catalog", Json::object());
        check(toolCatalog.isObject() && toolCatalog.find("ok") != nullptr &&
                  toolCatalog.find("ok")->asBool(),
              "opencode.toolloop.catalog_cache");
        check(
            host->submit(CommandEnvelope{3, "openView", objectOf({{"session", Json(toolSession)}})})
                .has_value(),
            "opencode.toolloop.open_view");
        auto toolInput = host->submit(CommandEnvelope{4, "sendInput",
                                                      objectOf({{"session", Json(toolSession)},
                                                                {"text", Json("TOOL_LOOP_MARKER")},
                                                                {"mode", Json("prompt")}})});
        check(toolInput.has_value() &&
                  pollIdle(*host, toolSession, thinking::test::scaledTimeout(8000)),
              "opencode.toolloop.idle");
        check(server.requestsFor("/anthropic/v1/messages").size() == 3,
              "opencode.toolloop.three_requests");
        SessionStore toolStore(root);
        auto ro = toolStore.openReadOnly(toolSession);
        if (ro) {
            const auto &state = ro->state();
            const Json live = docOf(state, "live");
            check(live.isObject() && live.find("status") != nullptr &&
                      live.find("status")->asString() == "idle" &&
                      (live.find("runFailure") == nullptr || live.find("runFailure")->isNull()),
                  "opencode.toolloop.no_run_failure");
            int toolResultCount = 0;
            for (const auto &id : state.entryOrder) {
                const auto it = state.entries.find(id);
                if (it == state.entries.end() || it->second.kind != "tool_result") continue;
                const Json *name = it->second.body.find("name");
                const Json *content = it->second.body.find("content");
                if (name != nullptr && name->isString() && name->asString() == "Ls" &&
                    content != nullptr && content->isString() &&
                    content->asString().contains("tool-loop-marker.txt")) {
                    ++toolResultCount;
                }
            }
            check(toolResultCount == 2, "opencode.toolloop.two_tool_results");
            check(lastAssistantText(state) == "opencode says hi",
                  "opencode.toolloop.second_assistant_text");
        }

        // 6) compact 任务同样解析 opencode 路由并使用路由输出上限（不再 no_model）。
        const std::size_t beforeCompact = server.requestsFor("/anthropic/v1/messages").size();
        auto compact =
            host->submit(CommandEnvelope{5, "compact", objectOf({{"session", Json(toolSession)}})});
        check(compact.has_value(), "opencode.compact.command");
        bool compacted = false;
        const auto deadline =
            std::chrono::steady_clock::now() + thinking::test::scaledTimeout(5000);
        while (std::chrono::steady_clock::now() < deadline) {
            SessionStore compactStore(root);
            auto compactRo = compactStore.openReadOnly(toolSession);
            if (compactRo) {
                bool hasEntry = false;
                for (const auto &id : compactRo->state().entryOrder) {
                    const auto it = compactRo->state().entries.find(id);
                    if (it != ro->state().entries.end() && it->second.kind == "compaction") {
                        hasEntry = true;
                    }
                }
                if (hasEntry) {
                    compacted = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(compacted, "opencode.compact.route_done");
        const auto compactRequests = server.requestsFor("/anthropic/v1/messages");
        check(compactRequests.size() == beforeCompact + 1, "opencode.compact.one_summary_request");
        if (!compactRequests.empty()) {
            const std::string &summaryBody = compactRequests.back().body;
            check(summaryBody.contains("You compress conversations into structured summaries") &&
                      summaryBody.contains("\"max_tokens\":8192") &&
                      !summaryBody.contains("cache_control"),
                  "opencode.compact.summary_max_tokens_and_no_cache");
        }
    }

    check(host->shutdown().has_value(), "opencode.shutdown");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
