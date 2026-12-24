#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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
#include "kernel/task/step.h"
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
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;
namespace kernel = thinking::kernel;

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

class MockMcpHttpServer {
public:
    MockMcpHttpServer() : listenFd(::socket(AF_INET, SOCK_STREAM, 0)) {
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
              "mcp.http.bind");
        ::listen(listenFd, 16);
        socklen_t len = sizeof(addr);
        ::getsockname(listenFd, reinterpret_cast<sockaddr *>(&addr), &len);
        port = ntohs(addr.sin_port);
        thread = std::thread([this] { acceptLoop(); });
    }

    ~MockMcpHttpServer() {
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

    bool sawTestHeader() const { return testHeader.load(); }
    int callCount() const { return calls.load(); }
    std::vector<std::string> bodies() {
        std::scoped_lock lock(mutex);
        return bodiesList;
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
        std::size_t contentLength = 0;
        std::string lower = buffer.substr(0, headerEnd);
        for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const std::size_t clPos = lower.find("content-length:");
        if (clPos != std::string::npos) {
            contentLength = static_cast<std::size_t>(std::stoull(buffer.substr(clPos + 15)));
        }
        if (lower.contains("x-test: yes")) testHeader.store(true);
        while (buffer.size() < headerEnd + contentLength) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        const std::string body =
            buffer.size() >= headerEnd ? buffer.substr(headerEnd, contentLength) : "";
        {
            std::scoped_lock lock(mutex);
            bodiesList.push_back(body);
        }
        auto parsed = kernel::parseJson(body);
        if (!parsed || !parsed->isObject()) return;
        const Json *id = parsed->find("id");
        const Json *method = parsed->find("method");
        Json::Object response{{"jsonrpc", Json("2.0")},
                              {"id", id != nullptr ? *id : Json(nullptr)}};
        std::string methodName = method && method->isString() ? method->asString() : "";
        if (methodName == "initialize") {
            response.emplace("result",
                             objectOf({{"protocolVersion", Json("2024-11-05")},
                                       {"capabilities", Json::object()},
                                       {"serverInfo", objectOf({{"name", Json("mock-http")},
                                                                {"version", Json("1.0")}})}}));
        } else if (methodName == "tools/list") {
            Json::Array tools;
            tools.emplace_back(objectOf(
                {{"name", Json("ping")},
                 {"description", Json("Ping tool")},
                 {"inputSchema",
                  objectOf(
                      {{"type", Json("object")},
                       {"properties", objectOf({{"value", objectOf({{"type", Json("string")}})}})},
                       {"required", Json(Json::Array{Json("value")})}})}}));
            response.emplace("result", objectOf({{"tools", Json(std::move(tools))}}));
        } else if (methodName == "tools/call") {
            calls.fetch_add(1);
            const Json *params = parsed->find("params");
            const Json *name = params && params->isObject() ? params->find("name") : nullptr;
            const Json *arguments =
                params && params->isObject() ? params->find("arguments") : nullptr;
            const Json *value =
                arguments && arguments->isObject() ? arguments->find("value") : nullptr;
            const std::string tool = name && name->isString() ? name->asString() : "";
            const std::string argValue = value && value->isString() ? value->asString() : "";
            Json::Array content;
            content.emplace_back(
                objectOf({{"type", Json("text")},
                          {"text", Json(tool == "ping" ? "pong:" + argValue : "unknown")}}));
            response.emplace("result", objectOf({{"content", Json(std::move(content))},
                                                 {"isError", Json(false)}}));
        } else {
            response.emplace("result", Json::object());
        }
        const std::string out = canonical(Json(std::move(response)));
        sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                        std::to_string(out.size()) + "\r\nConnection: close\r\n\r\n" + out);
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::atomic<bool> testHeader{false};
    std::atomic<int> calls{0};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::mutex mutex;
    std::vector<std::string> bodiesList;
};

class MockLlmServer {
public:
    MockLlmServer() : listenFd(::socket(AF_INET, SOCK_STREAM, 0)) {
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
              "mcp.llm.bind");
        ::listen(listenFd, 16);
        socklen_t len = sizeof(addr);
        ::getsockname(listenFd, reinterpret_cast<sockaddr *>(&addr), &len);
        port = ntohs(addr.sin_port);
        thread = std::thread([this] { acceptLoop(); });
    }

    ~MockLlmServer() {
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

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port) + "/v1/mcp"; }
    std::vector<std::string> bodies() {
        std::scoped_lock lock(mutex);
        return bodiesList;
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
            bodiesList.push_back(body);
            hit = bodiesList.size();
        }
        std::string stream;
        if (hit == 1) {
            stream =
                toolStream("call_mcp_1", "stdio_srv__echo", objectOf({{"text", Json("hello")}}));
        } else {
            stream = textStream("mcp done");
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
    std::vector<std::string> bodiesList;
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
        check(false, "mcp.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static std::string createSession(Host &host, const std::string &cwd, const std::string &title) {
    auto created = host.submit(CommandEnvelope{
        1, "createSession",
        objectOf({{"cwd", Json(cwd)}, {"title", Json(title)}, {"approvalMode", Json("auto")}})});
    if (!created) {
        check(false, "mcp.create_session");
        return "";
    }
    return created->find("sessionId")->asString();
}

static void writeLlmConfig(const std::string &root, const std::string &sessionId,
                           const std::string &url) {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) return;
    auto committed = session->commit(
        {Op{thinking::kernel::DocOp{
             "x.generation.llm", 1,
             objectOf({{"url", Json(url)}, {"wire", Json("anthropic-messages")}})}},
         Op{thinking::kernel::DocOp{"x.compaction", 1,
                                    objectOf({{"autoCompactThreshold", Json(100000000)}})}}});
    check(committed.has_value(), "mcp.write_llm_config");
}

static bool pollIdle(Host &host, const std::string &sessionId, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 20);
        if (!events) return false;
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

static std::expected<thinking::kernel::Session, thinking::kernel::Error> openWritableRetry(
    const std::string &root, const std::string &sessionId) {
    SessionStore store(root);
    for (int attempt = 0; attempt < 300; ++attempt) {
        auto session = store.openWritable(sessionId);
        if (session) return session;
        if (session.error().code != "session_busy") {
            return std::unexpected(session.error());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return std::unexpected(thinking::kernel::Error{"session_busy", "retry timeout"});
}

static std::string runDirectTool(Host &host, const std::string &root, const std::string &sessionId,
                                 const std::string &callId, const std::string &name,
                                 const Json &args) {
    std::string tid;
    {
        auto session = openWritableRetry(root, sessionId);
        if (!session) return "";
        const std::uint64_t seq = session->state().seq + 1;
        tid = taskId(seq, 0);
        TaskOp create;
        create.type = "create";
        create.id = tid;
        create.name = "tool";
        create.version = "0.1.0";
        create.phase = "run";
        create.checkpoint =
            objectOf({{"callId", Json(callId)}, {"name", Json(name)}, {"args", args}});
        if (!session->commit({Op{create}})) return "";
    }
    const auto deadline = std::chrono::steady_clock::now() + thinking::test::scaledTimeout(8000);
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 10);
        if (!events) break;
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (!ro) continue;
        const auto taskIt = ro->state().tasks.find(tid);
        if (taskIt == ro->state().tasks.end()) continue;
        if (taskIt->second.status != "done" && taskIt->second.status != "failed") continue;
        for (const auto &id : ro->state().entryOrder) {
            const auto entryIt = ro->state().entries.find(id);
            if (entryIt == ro->state().entries.end() || entryIt->second.kind != "tool_result") {
                continue;
            }
            const Json *toolUseId = entryIt->second.body.find("toolUseId");
            if (toolUseId != nullptr && toolUseId->isString() && toolUseId->asString() == callId) {
                const Json *content = entryIt->second.body.find("content");
                if (content != nullptr && content->isString()) return content->asString();
                if (content != nullptr) return canonical(*content);
            }
        }
        return "";
    }
    return "";
}

constexpr const char *kMockStdioScript = R"PY(
import json
import os
import sys
if len(sys.argv) > 1:
    with open(sys.argv[1], 'w') as f:
        f.write(str(os.getpid()))
    sys.stdout.flush()
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        msg = json.loads(line)
    except Exception:
        continue
    if 'id' not in msg:
        continue
    mid = msg['id']
    method = msg.get('method')
    params = msg.get('params') or {}
    if method == 'initialize':
        resp = {'jsonrpc': '2.0', 'id': mid, 'result': {
            'protocolVersion': '2024-11-05', 'capabilities': {},
            'serverInfo': {'name': 'mock-stdio', 'version': '1.0'}}}
    elif method == 'tools/list':
        resp = {'jsonrpc': '2.0', 'id': mid, 'result': {'tools': [
            {'name': 'echo', 'description': 'Echo text',
             'inputSchema': {'type': 'object', 'properties': {'text': {'type': 'string'}},
                             'required': ['text']}},
            {'name': 'structured', 'description': 'Structured tool',
             'inputSchema': {'type': 'object', 'properties': {}},
             'outputSchema': {'type': 'object', 'properties': {'answer': {'type': 'string'}}}},
        ]}}
    elif method == 'tools/call':
        name = params.get('name')
        args = params.get('arguments') or {}
        if name == 'echo':
            resp = {'jsonrpc': '2.0', 'id': mid, 'result': {
                'content': [{'type': 'text', 'text': 'echo:' + str(args.get('text', ''))}],
                'isError': False}}
        elif name == 'structured':
            resp = {'jsonrpc': '2.0', 'id': mid, 'result': {
                'content': [{'type': 'text', 'text': 'structured-ok'}],
                'structuredContent': {'answer': '42'}, 'isError': False}}
        else:
            resp = {'jsonrpc': '2.0', 'id': mid, 'result': {
                'content': [{'type': 'text', 'text': 'unknown tool'}], 'isError': True}}
    else:
        resp = {'jsonrpc': '2.0', 'id': mid, 'result': {}}
    sys.stdout.write(json.dumps(resp) + '\n')
    sys.stdout.flush()
)PY";

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-mcp-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string root = baseStr + "/sessions";
    const std::string work = baseStr + "/work";
    const std::string home = baseStr + "/home";
    std::filesystem::create_directories(work + "/.agents");
    std::filesystem::create_directories(home + "/.config/thinking");
    const std::string script = baseStr + "/mock_mcp.py";
    const std::string pidFile = baseStr + "/mcp.pid";
    check(thinking::kernel::writeAtomicFile(script, kMockStdioScript).has_value(),
          "mcp.setup.script");
    const char *oldHome = std::getenv("HOME");
    const std::string oldHomeStr = oldHome != nullptr ? oldHome : "";
    ::setenv("HOME", home.c_str(), 1);

    MockMcpHttpServer http;
    const std::string httpUrl = http.url("/mcp");
    const std::string projectConfig = canonical(Json(objectOf(
        {{"mcpServers",
          Json(objectOf(
              {{"stdio_srv",
                Json(objectOf({{"command", Json("python3")},
                               {"args", Json(Json::Array{Json(script), Json(pidFile)})}}))},
               {"http_srv",
                Json(objectOf({{"url", Json(httpUrl)},
                               {"headers", Json(objectOf({{"x-test", Json("yes")}}))}}))},
               {"bad_srv", Json(objectOf({{"command", Json("/nonexistent/mcp-server")}}))}}))}})));
    check(thinking::kernel::writeAtomicFile(work + "/.agents/mcp.json", projectConfig).has_value(),
          "mcp.setup.project_config");
    const std::string userConfig = canonical(Json(
        objectOf({{"mcpServers",
                   Json(objectOf({{"user_srv", Json(objectOf({{"url", Json(httpUrl)}}))}}))}})));
    check(thinking::kernel::writeAtomicFile(home + "/.config/thinking/mcp.json", userConfig)
              .has_value(),
          "mcp.setup.user_config");

    MockLlmServer llm;
    auto host = makeHost(root);
    if (!host) return 1;
    const std::string sessionId = createSession(*host, work, "MCP Test");
    if (sessionId.empty()) return 1;
    writeLlmConfig(root, sessionId, llm.url());
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "mcp.open_view");
    auto input = host->submit(CommandEnvelope{
        2, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("use mcp")}, {"mode", Json("prompt")}})});
    check(input.has_value(), "mcp.send_input");
    check(pollIdle(*host, sessionId, thinking::test::scaledTimeout(8000)), "mcp.generation_idle");

    const auto bodies = llm.bodies();
    check(bodies.size() == 2, "mcp.two_llm_requests");
    if (!bodies.empty()) {
        check(bodies[0].contains("stdio_srv__echo") && bodies[0].contains("http_srv__ping") &&
                  bodies[0].contains("user_srv__ping") && !bodies[0].contains("bad_srv__"),
              "mcp.tools_registered_in_prompt_request");
        check(bodies[1].contains("echo:hello"), "mcp.stdio_call_result_in_context");
    }
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    std::string toolResult;
    if (ro) {
        for (const auto &id : ro->state().entryOrder) {
            const auto it = ro->state().entries.find(id);
            if (it == ro->state().entries.end() || it->second.kind != "tool_result") continue;
            const Json *content = it->second.body.find("content");
            if (content != nullptr && content->isString()) toolResult = content->asString();
        }
    }
    check(toolResult == "echo:hello", "mcp.stdio_tool_result_entry");
    check(http.sawTestHeader(), "mcp.http_configured_header");
    const std::string httpResult = runDirectTool(
        *host, root, sessionId, "call_http", "http_srv__ping", objectOf({{"value", Json("v1")}}));
    check(httpResult == "pong:v1", "mcp.http_call_result");
    const std::string userResult = runDirectTool(
        *host, root, sessionId, "call_user", "user_srv__ping", objectOf({{"value", Json("v2")}}));
    check(userResult == "pong:v2", "mcp.user_config_tool_call");
    const std::string structuredResult = runDirectTool(*host, root, sessionId, "call_structured",
                                                       "stdio_srv__structured", Json::object());
    check(structuredResult == "structured-ok", "mcp.structured_content_tool");
    int pid = 0;
    if (auto pidText = thinking::kernel::readWholeFile(pidFile); pidText && !pidText->empty()) {
        pid = std::stoi(*pidText);
    }
    check(pid > 0 && ::kill(pid, 0) == 0, "mcp.stdio_child_alive");
    check(host->shutdown().has_value(), "mcp.shutdown");
    bool killed = false;
    for (int i = 0; i < 100 && pid > 0; ++i) {
        if (::kill(pid, 0) != 0 && errno == ESRCH) {
            killed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(killed, "mcp.stdio_child_killed_on_shutdown");

    if (!oldHomeStr.empty())
        ::setenv("HOME", oldHomeStr.c_str(), 1);
    else
        ::unsetenv("HOME");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
