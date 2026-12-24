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

#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/signal/sha256.h"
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
using thinking::kernel::sha256Hex;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;

static int g_fail = 0;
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
               R"({"type":"message_start","message":{"id":"msg_a","model":"mock-model","usage":{"input_tokens":10,"cache_read_input_tokens":3,"cache_creation_input_tokens":4}}})") +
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

static std::string completionsStream(const std::string &text) {
    return "data: " + std::string(R"({"choices":[{"index":0,"delta":{"content":")") + text +
           R"("},"finish_reason":null}]})" + "\n\n" + "data: " +
           R"({"choices":[{"index":0,"delta":{},"finish_reason":"stop"}],"usage":{"prompt_tokens":2,"completion_tokens":1}})" +
           "\n\ndata: [DONE]\n\n";
}

static std::string responsesStream(const std::string &text) {
    return sseEvent(
               "response.output_text.delta",
               std::string(
                   R"({"type":"response.output_text.delta","output_index":0,"content_index":0,"delta":")") +
                   text + R"("})") +
           sseEvent(
               "response.completed",
               std::string(
                   R"({"type":"response.completed","response":{"id":"resp_1","status":"completed","usage":{"input_tokens":2,"output_tokens":1},"output":[{"id":"msg_1","type":"message","content":[{"type":"output_text","text":")") +
                   text + R"("}]}]}})");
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
              "misc.mock.bind");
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
        {
            std::scoped_lock lock(mutex);
            bodiesMap[path].push_back(body);
        }
        std::string stream;
        if (path == "/v1/anthropic") {
            stream = anthropicStream("Hello misc");
        } else if (path == "/v1/openai") {
            stream = completionsStream("OpenAI done");
        } else if (path == "/v1/responses") {
            stream = responsesStream("Responses done");
        } else {
            stream = anthropicStream("unknown");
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

static std::string makeStructuredExtension(const std::filesystem::path &base) {
    const auto dist = base / "dist";
    std::filesystem::create_directories(dist);
    const std::string source = R"JS(
var __thinkingExtension = { default: {
  name: "misc",
  version: "1.0.0",
  tools: [
    { name: "Structured", description: "Structured output tool.",
      parameters: { type: "object", properties: {} },
      outputSchema: { type: "object", properties: { answer: { type: "string" } }, required: ["answer"] },
      replay: { class: "pure" }, requires: [], readOnly: true, requiresApproval: false,
      execute: function () { return { output: "summary", structuredContent: { answer: "42" } }; } }
  ]
} };
)JS";
    check(thinking::kernel::writeAtomicFile((dist / "misc-1.0.0.js").string(), source).has_value(),
          "misc.setup.write_bundle");
    const std::string manifest =
        canonical(Json(Json::Array{objectOf({{"name", Json("misc")},
                                             {"version", Json("1.0.0")},
                                             {"sha256", Json(sha256Hex(source))},
                                             {"file", Json("misc-1.0.0.js")}})}));
    check(
        thinking::kernel::writeAtomicFile((dist / "manifest.json").string(), manifest).has_value(),
        "misc.setup.write_manifest");
    return base.string();
}

static std::string defaultManifestPath() { return manifestPath(); }

static std::unique_ptr<Host> makeHost(const std::string &root, const std::string &extDir) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = defaultManifestPath();
    if (!extDir.empty()) options.extensionsDir = extDir;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "misc.host_create");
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
        check(false, "misc.create_session");
        return "";
    }
    return created->find("sessionId")->asString();
}

static void configureSession(const std::string &root, const std::string &sessionId,
                             const std::string &url, const std::string &wire) {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) return;
    auto committed = session->commit(
        {Op{thinking::kernel::DocOp{"x.generation.llm", 1,
                                    objectOf({{"url", Json(url)}, {"wire", Json(wire)}})}},
         Op{thinking::kernel::DocOp{"x.compaction", 1,
                                    objectOf({{"autoCompactThreshold", Json(100000000)}})}}});
    check(committed.has_value(), "misc.write_config");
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

static Json docOf(const thinking::kernel::SessionState &state, const std::string &name) {
    const auto it = state.docs.find(name);
    return it == state.docs.end() ? Json(nullptr) : it->second.value;
}

static bool sendPrompt(Host &host, const std::string &sessionId, const std::string &text) {
    for (;;) {
        auto pending = host.poll(256, 0);
        if (!pending || pending->empty()) break;
    }
    auto input = host.submit(CommandEnvelope{
        2, "sendInput",
        objectOf({{"session", Json(sessionId)}, {"text", Json(text)}, {"mode", Json("prompt")}})});
    if (!input) return false;
    return pollIdle(host, sessionId, thinking::test::scaledTimeout(8000));
}

static std::expected<thinking::kernel::Session, thinking::kernel::Error> openWritableRetry(
    const std::string &root, const std::string &sessionId) {
    SessionStore store(root);
    for (int attempt = 0; attempt < 300; ++attempt) {
        auto session = store.openWritable(sessionId);
        if (session) return session;
        if (session.error().code != "session_busy") return std::unexpected(session.error());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return std::unexpected(thinking::kernel::Error{"session_busy", "retry timeout"});
}

struct DirectResult {
    std::string content;
    Json taskResult = Json(nullptr);
    Json entryBody = Json(nullptr);
};

static DirectResult runDirectTool(Host &host, const std::string &root, const std::string &sessionId,
                                  const std::string &callId, const std::string &name) {
    DirectResult result;
    std::string tid;
    {
        auto session = openWritableRetry(root, sessionId);
        if (!session) return result;
        const std::uint64_t seq = session->state().seq + 1;
        tid = taskId(seq, 0);
        TaskOp create;
        create.type = "create";
        create.id = tid;
        create.name = "tool";
        create.version = "0.1.0";
        create.phase = "run";
        create.checkpoint =
            objectOf({{"callId", Json(callId)}, {"name", Json(name)}, {"args", Json::object()}});
        if (!session->commit({Op{create}})) return result;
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
        if (taskIt->second.result) result.taskResult = *taskIt->second.result;
        for (const auto &id : ro->state().entryOrder) {
            const auto entryIt = ro->state().entries.find(id);
            if (entryIt == ro->state().entries.end() || entryIt->second.kind != "tool_result") {
                continue;
            }
            const Json *toolUseId = entryIt->second.body.find("toolUseId");
            if (toolUseId != nullptr && toolUseId->isString() && toolUseId->asString() == callId) {
                result.entryBody = entryIt->second.body;
                const Json *content = entryIt->second.body.find("content");
                if (content != nullptr) {
                    result.content =
                        content->isString() ? content->asString() : canonical(*content);
                }
            }
        }
        break;
    }
    return result;
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-misc-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string root = baseStr + "/sessions";
    const std::string work = baseStr + "/work";
    std::filesystem::create_directories(work);
    const std::string extDir = makeStructuredExtension(base / "exts");
    MockSseServer server;
    auto host = makeHost(root, extDir);
    if (!host) return 1;

    // 1) title + usage 累计 + live.contextTokens。
    const std::string titleSession = createSession(*host, work, "");
    check(!titleSession.empty(), "misc.title_session");
    configureSession(root, titleSession, server.url("/v1/anthropic"), "anthropic-messages");
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(titleSession)}})})
              .has_value(),
          "misc.title_open_view");
    const std::string rawPrompt = "First line\nSecond line " + std::string(100, 'z');
    check(sendPrompt(*host, titleSession, rawPrompt), "misc.title_first_run");
    {
        SessionStore store(root);
        auto ro = store.openReadOnly(titleSession);
        if (ro) {
            const Json meta = docOf(ro->state(), "meta");
            const std::string expectedTitle =
                ("First line Second line " + std::string(100, 'z')).substr(0, 60);
            const Json *title = meta.find("title");
            check(title != nullptr && title->isString() && title->asString() == expectedTitle &&
                      !title->asString().contains('\n'),
                  "misc.title_derived_first_user_60");
            const Json usage = docOf(ro->state(), "usage");
            check(usage.isObject() && usage.find("input")->asInt() == 10 &&
                      usage.find("output")->asInt() == 5 && usage.find("cacheRead")->asInt() == 3 &&
                      usage.find("cacheWrite")->asInt() == 4,
                  "misc.usage_first_run");
            const Json live = docOf(ro->state(), "live");
            const Json *contextTokens = live.isObject() ? live.find("contextTokens") : nullptr;
            check(contextTokens != nullptr && contextTokens->isInt() && contextTokens->asInt() > 0,
                  "misc.live_context_tokens");
        }
    }
    check(sendPrompt(*host, titleSession, "second prompt"), "misc.title_second_run");
    {
        SessionStore store(root);
        auto ro = store.openReadOnly(titleSession);
        if (ro) {
            const Json meta = docOf(ro->state(), "meta");
            const std::string expectedTitle =
                ("First line Second line " + std::string(100, 'z')).substr(0, 60);
            check(meta.find("title") != nullptr && meta.find("title")->asString() == expectedTitle,
                  "misc.title_not_overwritten");
            const Json usage = docOf(ro->state(), "usage");
            check(usage.isObject() && usage.find("input")->asInt() == 20 &&
                      usage.find("output")->asInt() == 10 &&
                      usage.find("cacheRead")->asInt() == 6 &&
                      usage.find("cacheWrite")->asInt() == 8,
                  "misc.usage_accumulated_two_runs");
        }
    }
    const auto anthBodies = server.bodies("/v1/anthropic");
    check(!anthBodies.empty() && !anthBodies.back().contains("response_format"),
          "misc.anthropic_ignores_response_format");

    // 2) structuredContent 不透进模型内容 + tool task result 保留。
    auto structured = runDirectTool(*host, root, titleSession, "call_structured", "Structured");
    check(structured.content == "summary", "misc.structured_output_visible");
    check(structured.entryBody.isObject() &&
              structured.entryBody.find("structuredContent") != nullptr &&
              structured.entryBody.find("structuredContent")->find("answer")->asString() == "42",
          "misc.structured_content_entry");
    check(structured.taskResult.isObject() &&
              structured.taskResult.find("structuredContent") != nullptr &&
              structured.taskResult.find("structuredContent")->find("answer")->asString() == "42",
          "misc.structured_content_task_result");
    check(structured.entryBody.find("content")->asString() == "summary" &&
              !structured.entryBody.find("content")->asString().contains("42"),
          "misc.structured_not_in_content");

    // 3) outputSchema -> OpenAI completions response_format/json_schema 透传。
    const std::string openaiSession = createSession(*host, work, "Structured OpenAI");
    check(!openaiSession.empty(), "misc.openai_session");
    configureSession(root, openaiSession, server.url("/v1/openai"), "openai-completions");
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(openaiSession)}})})
              .has_value(),
          "misc.openai_open_view");
    check(sendPrompt(*host, openaiSession, "structured please"), "misc.openai_run");
    const auto openaiBodies = server.bodies("/v1/openai");
    check(!openaiBodies.empty() && openaiBodies.back().contains("\"response_format\"") &&
              openaiBodies.back().contains("\"json_schema\"") &&
              openaiBodies.back().contains("\"answer\""),
          "misc.openai_response_format_json_schema");
    check(!openaiBodies.empty() && openaiBodies.back().contains("Structured"),
          "misc.openai_tools_include_schema_tool");

    // 4) OpenAI responses wire 的 text.format 透传。
    const std::string responsesSession = createSession(*host, work, "Structured Responses");
    if (!responsesSession.empty()) {
        configureSession(root, responsesSession, server.url("/v1/responses"), "openai-responses");
        check(host->submit(CommandEnvelope{2, "openView",
                                           objectOf({{"session", Json(responsesSession)}})})
                  .has_value(),
              "misc.responses_open_view");
        check(sendPrompt(*host, responsesSession, "structured responses"), "misc.responses_run");
        const auto responseBodies = server.bodies("/v1/responses");
        check(!responseBodies.empty() && responseBodies.back().contains("\"text\":{\"format\"") &&
                  responseBodies.back().contains("\"json_schema\"") &&
                  responseBodies.back().contains("\"answer\""),
              "misc.responses_text_format_json_schema");
    }

    check(host->shutdown().has_value(), "misc.shutdown");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
