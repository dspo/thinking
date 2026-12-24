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

#include "kernel/common/hash.h"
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
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::xxh3_hex;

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
               R"({"type":"message_start","message":{"id":"msg_1","model":"mock-model","usage":{"input_tokens":5,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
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

static std::string completionsStream(const std::string &text) {
    return "data: " + std::string(R"({"choices":[{"index":0,"delta":{"content":")") + text +
           R"("},"finish_reason":null}]})" + "\n\n" + "data: " +
           R"({"choices":[{"index":0,"delta":{},"finish_reason":"stop"}],"usage":{"prompt_tokens":5,"completion_tokens":2}})" +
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
               R"({"type":"response.completed","response":{"id":"resp_1","status":"completed","usage":{"input_tokens":5,"output_tokens":2},"output":[{"id":"msg_1","type":"message","content":[{"type":"output_text","text":")" +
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
              "recipe.mock.bind");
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

    int summaryHits(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = summaryMap.find(path);
        return it == summaryMap.end() ? 0 : it->second;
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

    static void sendJson(int fd, int status, const std::string &body) {
        sendAll(fd, "HTTP/1.1 " + std::to_string(status) +
                        " Error\r\nContent-Type: application/json\r\nContent-Length: " +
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
            if (isSummary) summaryMap[path] += 1;
        }
        if (path == "/v1/retry" && hit == 1) {
            sendJson(fd, 503, R"({"error":{"code":"server_error","message":"busy"}})");
            return;
        }
        std::string stream;
        if (path == "/v1/completions") {
            stream = completionsStream("completions ok");
        } else if (path == "/v1/responses") {
            stream = responsesStream("responses ok");
        } else if (path == "/v1/compact") {
            stream = anthropicStream(isSummary ? "SUMMARY" : "compacted ok");
        } else if (path == "/v1/retry") {
            stream = anthropicStream("retry ok");
        } else {
            stream = anthropicStream("anthropic ok");
        }
        sendAll(fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
        sendAll(fd, stream);
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::mutex mutex;
    std::map<std::string, std::vector<std::string>> bodiesMap;
    std::map<std::string, int> summaryMap;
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
        check(false, "recipe.host_create");
        return nullptr;
    }
    return std::move(*host);
}

static std::string createIdleSession(const std::string &root, const std::string &cwd) {
    auto host = makeHost(root);
    if (!host) return "";
    auto created = host->submit(CommandEnvelope{1, "createSession",
                                                objectOf({{"cwd", Json(cwd)},
                                                          {"title", Json("Recipe Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")},
                                                          {"approvalMode", Json("auto")}})});
    if (!created) {
        check(false, "recipe.create_session");
        return "";
    }
    const std::string sessionId = created->find("sessionId")->asString();
    check(host->shutdown().has_value(), "recipe.setup_shutdown");
    return sessionId;
}

static void writeDocs(const std::string &root, const std::string &sessionId,
                      const std::vector<Op> &ops) {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) {
        check(false, "recipe.open_writable");
        return;
    }
    auto committed = session->commit(ops);
    check(committed.has_value(), "recipe.write_docs");
}

static Json llmDoc(const std::string &url, const std::string &wire) {
    return objectOf({{"url", Json(url)}, {"wire", Json(wire)}});
}

static void drain(Host &host) {
    for (;;) {
        auto events = host.poll(128, 0);
        if (!events || events->empty()) break;
    }
}

static bool pollIdle(Host &host, std::chrono::milliseconds timeout) {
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

static void runPrompt(Host &host, const std::string &sessionId, const std::string &text,
                      const std::string &tag) {
    drain(host);
    auto input = host.submit(CommandEnvelope{
        10, "sendInput",
        objectOf({{"session", Json(sessionId)}, {"text", Json(text)}, {"mode", Json("prompt")}})});
    check(input.has_value(), (tag + ".send_input").c_str());
    check(pollIdle(host, thinking::test::scaledTimeout(10000)), (tag + ".idle").c_str());
}

static Json docOf(const thinking::kernel::SessionState &state, const std::string &name) {
    const auto it = state.docs.find(name);
    return it == state.docs.end() ? Json(nullptr) : it->second.value;
}

static const thinking::kernel::RecipeRecord *latestRecipe(
    const thinking::kernel::SessionState &state) {
    const thinking::kernel::RecipeRecord *latest = nullptr;
    std::uint64_t seq = 0;
    for (const auto &[id, recipe] : state.recipes) {
        (void)id;
        if (latest == nullptr || recipe.seq >= seq) {
            latest = &recipe;
            seq = recipe.seq;
        }
    }
    return latest;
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
    MockSseServer server;
    const auto base = std::filesystem::temp_directory_path() / "thinking-recipe-test";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    const std::string sessionId = createIdleSession(root, work);
    if (sessionId.empty()) return 1;
    writeDocs(
        root, sessionId,
        {Op{DocOp{"x.generation.llm", 1,
                  llmDoc(server.url("/v1/anthropic"), "anthropic-messages")}},
         Op{DocOp{"x.compaction", 1, objectOf({{"autoCompactThreshold", Json(100000000)}})}}});
    auto host = makeHost(root);
    if (!host) return 1;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "recipe.open_view");

    runPrompt(*host, sessionId, "normal prompt", "recipe.normal");
    {
        const auto bodies = server.bodies("/v1/anthropic");
        check(bodies.size() == 1, "recipe.anthropic.one_request");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro && !bodies.empty()) {
            const auto *recipe = latestRecipe(ro->state());
            check(recipe != nullptr && recipe->bodyHash == xxh3_hex(bodies[0]),
                  "recipe.anthropic.body_hash_matches_request");
            check(bodies[0].contains("\"cache_control\"") &&
                      bodies[0].contains("\"max_tokens\":16384") &&
                      bodies[0].contains("\"stream\":true"),
                  "recipe.anthropic.body_shape");
            check(lastAssistantText(ro->state()) == "anthropic ok", "recipe.anthropic.assistant");
        }
    }
    writeDocs(root, sessionId,
              {Op{DocOp{"x.generation.llm", 1,
                        llmDoc(server.url("/v1/completions"), "openai-completions")}}});
    runPrompt(*host, sessionId, "switch completions", "recipe.completions");
    {
        const auto bodies = server.bodies("/v1/completions");
        check(bodies.size() == 1, "recipe.completions.one_request");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro && !bodies.empty()) {
            const auto *recipe = latestRecipe(ro->state());
            check(recipe != nullptr && recipe->bodyHash == xxh3_hex(bodies[0]),
                  "recipe.completions.body_hash_matches_request");
            check(bodies[0].contains("\"role\":\"system\"") &&
                      bodies[0].contains("\"stream_options\"") &&
                      bodies[0].contains("\"reasoning_effort\":\"medium\"") &&
                      bodies[0].contains("\"type\":\"function\""),
                  "recipe.completions.body_shape");
            check(lastAssistantText(ro->state()) == "completions ok",
                  "recipe.completions.assistant");
            check(ro->state().recipes.size() == 2, "recipe.two_recipes_after_switch");
        }
    }
    writeDocs(root, sessionId,
              {Op{DocOp{"x.generation.llm", 1,
                        llmDoc(server.url("/v1/responses"), "openai-responses")}}});
    runPrompt(*host, sessionId, "switch responses", "recipe.responses");
    {
        const auto bodies = server.bodies("/v1/responses");
        check(bodies.size() == 1, "recipe.responses.one_request");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro && !bodies.empty()) {
            const auto *recipe = latestRecipe(ro->state());
            check(recipe != nullptr && recipe->bodyHash == xxh3_hex(bodies[0]),
                  "recipe.responses.body_hash_matches_request");
            check(bodies[0].contains("\"instructions\":") &&
                      bodies[0].contains(
                          "\"reasoning\":{\"effort\":\"medium\",\"summary\":\"auto\"}") &&
                      bodies[0].contains("\"max_output_tokens\":16384"),
                  "recipe.responses.body_shape");
            check(lastAssistantText(ro->state()) == "responses ok", "recipe.responses.assistant");
        }
    }
    {
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        Json agent = ro ? docOf(ro->state(), "agent") : Json::object();
        agent.asObject().insert_or_assign("systemPromptAppend", Json("APPENDED RULE"));
        writeDocs(root, sessionId,
                  {Op{DocOp{"agent", 1, std::move(agent)}},
                   Op{DocOp{"x.generation.llm", 1,
                            llmDoc(server.url("/v1/anthropic"), "anthropic-messages")}}});
    }
    runPrompt(*host, sessionId, "system change", "recipe.system");
    {
        const auto bodies = server.bodies("/v1/anthropic");
        check(bodies.size() == 2, "recipe.system.second_anthropic_request");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro && bodies.size() == 2) {
            const auto *recipe = latestRecipe(ro->state());
            check(recipe != nullptr && recipe->bodyHash == xxh3_hex(bodies[1]) &&
                      recipe->bodyHash != xxh3_hex(bodies[0]),
                  "recipe.system.body_hash_changed");
            check(bodies[1].contains("APPENDED RULE"), "recipe.system.addendum_in_body");
        }
    }
    writeDocs(
        root, sessionId,
        {Op{DocOp{"x.generation.llm", 1, llmDoc(server.url("/v1/retry"), "anthropic-messages")}}});
    runPrompt(*host, sessionId, "retry recipe", "recipe.retry");
    {
        const auto bodies = server.bodies("/v1/retry");
        check(bodies.size() == 2 && bodies[0] == bodies[1], "recipe.retry.same_body_bytes");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro && !bodies.empty()) {
            const auto *recipe = latestRecipe(ro->state());
            check(recipe != nullptr && recipe->bodyHash == xxh3_hex(bodies[0]),
                  "recipe.retry.body_hash_matches_request");
            check(lastAssistantText(ro->state()) == "retry ok", "recipe.retry.assistant");
        }
    }

    // 独立会话：compaction 后的 recipe bodyHash 与实际请求 bytes 一致。
    const std::string session2 = createIdleSession(root, work);
    {
        SessionStore store(root);
        auto session = store.openWritable(session2);
        if (!session) return 1;
        EntryOp pad;
        pad.kind = "user";
        pad.body = objectOf({{"message", objectOf({{"role", Json("user")},
                                                   {"content", Json(std::string(2000, 'x'))}})}});
        auto committed = session->commit(
            {Op{DocOp{"x.generation.llm", 1,
                      llmDoc(server.url("/v1/compact"), "anthropic-messages")}},
             Op{DocOp{"x.compaction", 1, objectOf({{"autoCompactThreshold", Json(100)}})}},
             Op{pad}});
        check(committed.has_value(), "recipe.compact_fixture");
    }
    auto host2 = makeHost(root);
    if (!host2) return 1;
    check(host2->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(session2)}})})
              .has_value(),
          "recipe.compact_open_view");
    drain(*host2);
    auto compactInput = host2->submit(CommandEnvelope{10, "sendInput",
                                                      objectOf({{"session", Json(session2)},
                                                                {"text", Json("compact recipe")},
                                                                {"mode", Json("prompt")}})});
    check(compactInput.has_value(), "recipe.compact.send_input");
    {
        const auto deadline =
            std::chrono::steady_clock::now() + thinking::test::scaledTimeout(8000);
        bool done = false;
        while (std::chrono::steady_clock::now() < deadline) {
            SessionStore peek(root);
            auto ro = peek.openReadOnly(session2);
            if (ro && ro->state().entries.size() > 2) {
                bool allTasksDone = !ro->state().tasks.empty();
                for (const auto &[id, task] : ro->state().tasks) {
                    (void)id;
                    if (task.status != "done") allTasksDone = false;
                }
                const auto live = docOf(ro->state(), "live");
                if (allTasksDone && live.isObject() && live.find("status") != nullptr &&
                    live.find("status")->asString() == "idle" &&
                    (live.find("runId") == nullptr || live.find("runId")->isNull())) {
                    done = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(done, "recipe.compact.idle");
    }
    {
        const auto bodies = server.bodies("/v1/compact");
        std::vector<std::string> mainBodies;
        for (const auto &body : bodies) {
            if (!body.contains("You compress conversations into structured summaries")) {
                mainBodies.push_back(body);
            }
        }
        check(server.summaryHits("/v1/compact") == 1 && mainBodies.size() == 1,
              "recipe.compact.summary_and_main");
        SessionStore store(root);
        auto ro = store.openReadOnly(session2);
        if (ro && !mainBodies.empty()) {
            const auto *recipe = latestRecipe(ro->state());
            check(recipe != nullptr && recipe->bodyHash == xxh3_hex(mainBodies[0]),
                  "recipe.compact.body_hash_matches_request");
            check(lastAssistantText(ro->state()) == "compacted ok", "recipe.compact.assistant");
        }
    }
    check(host->shutdown().has_value(), "recipe.shutdown_primary");
    check(host2->shutdown().has_value(), "recipe.shutdown_secondary");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
