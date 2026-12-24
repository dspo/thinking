#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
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

template <typename Pred>
static bool waitUntil(std::chrono::milliseconds timeout, Pred pred) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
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
    explicit MockSseServer(std::string workDir)
        : work(std::move(workDir)), listenFd(::socket(AF_INET, SOCK_STREAM, 0)) {
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
              "chaos.mock.bind");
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

    int childHits(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = childHitsMap.find(path);
        return it == childHitsMap.end() ? 0 : it->second;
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
            const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) return;
            sent += static_cast<std::size_t>(n);
        }
    }

    static void sendSse(int fd, const std::string &stream) {
        sendAll(fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
        sendAll(fd, stream);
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
        int childHit = 0;
        {
            std::scoped_lock lock(mutex);
            hit = ++hitsMap[path];
            bodiesMap[path].push_back(body);
            if (path == "/v1/sub" && !body.contains("tool_result") &&
                body.contains("SUBAGENT_KILL_CHILD")) {
                childHit = ++childHitsMap[path];
            }
        }
        if (path == "/v1/gen") {
            if (hit == 1) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1200));
                sendSse(fd, textStream("stale generation"));
            } else {
                sendSse(fd, textStream("gen recovered"));
            }
            return;
        }
        if (path == "/v1/tool-kill") {
            if (body.contains("tool_result")) {
                sendSse(fd, textStream("after uncertain tool"));
                return;
            }
            const std::string command = "echo ran >> '" + work + "/tool-count' && touch '" + work +
                                        "/tool-marker' && sleep 0.6 && echo tool-ok";
            sendSse(fd, toolUseStream("call_bash", "Bash", objectOf({{"command", Json(command)}})));
            return;
        }
        if (path == "/v1/approval-kill") {
            if (body.contains("tool_result")) {
                sendSse(fd, textStream("approval recovered"));
                return;
            }
            sendSse(fd, toolUseStream("call_write", "Write",
                                      objectOf({{"path", Json(work + "/approved.txt")},
                                                {"content", Json("approved-by-e2e")}})));
            return;
        }
        if (path == "/v1/sub") {
            if (body.contains("tool_result")) {
                sendSse(fd, textStream("parent background done"));
                return;
            }
            if (body.contains("SUBAGENT_KILL_CHILD")) {
                if (childHit == 1) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
                    sendSse(fd, textStream("stale child"));
                } else {
                    sendSse(fd, textStream("subagent recovered"));
                }
                return;
            }
            sendSse(fd, toolUseStream("call_dispatch", "dispatch",
                                      objectOf({{"task", Json("SUBAGENT_KILL_CHILD")},
                                                {"mode", Json("background")},
                                                {"name", Json("worker")}})));
            return;
        }
        if (path == "/v1/codemode") {
            if (body.contains("tool_result")) {
                sendSse(fd, textStream("after codemode uncertain"));
                return;
            }
            const std::string command = "echo ran >> '" + work + "/cm-count'; touch '" + work +
                                        "/cm-marker'; sleep 0.6; echo cm-ok";
            const std::string escaped = escapeJsonString(command);
            const std::string code = "const r = await tools.Bash({command: \"" + escaped +
                                     "\"});\nreturn 'cm:' + r.output + ':' + String(r.isError);";
            sendSse(fd, toolUseStream("call_cm", "codemode", objectOf({{"code", Json(code)}})));
            return;
        }
        sendSse(fd, textStream("unexpected chaos path"));
    }

    std::string work;
    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::mutex mutex;
    std::map<std::string, int> hitsMap;
    std::map<std::string, int> childHitsMap;
    std::map<std::string, std::vector<std::string>> bodiesMap;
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
        check(false, "chaos.host_create");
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
                                                          {"title", Json("Chaos Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")},
                                                          {"approvalMode", Json(approvalMode)}})});
    if (!created) {
        check(false, "chaos.create_session");
        return "";
    }
    std::string sessionId = created->find("sessionId")->asString();
    check(host->shutdown().has_value(), "chaos.setup_shutdown");
    return sessionId;
}

static void writeConfig(const std::string &root, const std::string &sessionId,
                        const std::string &url) {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) {
        check(false, "chaos.open_config");
        return;
    }
    auto committed = session->commit(
        {Op{DocOp{"x.generation.llm", 1,
                  objectOf({{"url", Json(url)}, {"wire", Json("anthropic-messages")}})}},
         Op{DocOp{"x.compaction", 1, objectOf({{"autoCompactThreshold", Json(100000000)}})}}});
    check(committed.has_value(), "chaos.write_config");
}

static std::string executablePath(const char *argv0) {
#if defined(__APPLE__)
    char buffer[4096];
    uint32_t size = sizeof(buffer);
    if (_NSGetExecutablePath(buffer, &size) == 0) {
        std::error_code ec;
        auto canonical = std::filesystem::weakly_canonical(buffer, ec);
        return ec ? std::string(buffer) : canonical.string();
    }
#elif defined(__linux__)
    std::error_code ec;
    auto link = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) return link.string();
#endif
    return argv0 != nullptr ? std::string(argv0) : std::string();
}

static pid_t spawnTestChild(const std::string &exePath, const std::vector<std::string> &args) {
    std::vector<std::string> storage;
    storage.push_back(exePath);
    storage.emplace_back("--chaos-child");
    for (const auto &arg : args) storage.emplace_back(arg);
    std::vector<char *> pointers;
    pointers.reserve(storage.size() + 1);
    for (auto &item : storage) pointers.push_back(item.data());
    pointers.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::execv(exePath.c_str(), pointers.data());
        ::_exit(127);
    }
    return pid;
}

static bool killAndWait(pid_t pid) {
    if (pid <= 0) return false;
    if (::kill(pid, SIGKILL) != 0) return false;
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
}

static void childKeepAlive() {
    for (;;) std::this_thread::sleep_for(std::chrono::milliseconds(200));
}

static void childRunPrompt(const std::string &root, const std::string &sessionId,
                           const std::string &text) {
    auto host = makeHost(root);
    if (!host) ::_exit(2);
    auto view =
        host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})});
    auto input = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf({{"session", Json(sessionId)}, {"text", Json(text)}, {"mode", Json("prompt")}})});
    if (!view || !input) ::_exit(4);
    childKeepAlive();
}

static void childPromptUntilGate(const std::string &root, const std::string &sessionId,
                                 const std::string &text, const std::string &markerPath) {
    auto host = makeHost(root);
    if (!host) ::_exit(2);
    auto view =
        host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})});
    auto input = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf({{"session", Json(sessionId)}, {"text", Json(text)}, {"mode", Json("prompt")}})});
    if (!view || !input) ::_exit(4);
    SessionStore store(root);
    const bool found = waitUntil(thinking::test::scaledTimeout(9000), [&] {
        auto ro = store.openReadOnly(sessionId);
        if (!ro) return false;
        const auto it = ro->state().docs.find("live");
        if (it == ro->state().docs.end() || !it->second.value.isObject()) return false;
        const Json *gate = it->second.value.find("pendingGate");
        if (gate == nullptr || !gate->isObject()) return false;
        const Json *key = gate->find("key");
        if (key == nullptr || !key->isString()) return false;
        auto written = thinking::kernel::writeAtomicFile(markerPath, key->asString());
        return written.has_value();
    });
    if (!found) ::_exit(3);
    childKeepAlive();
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
        if (block.find("type") != nullptr && block.find("type")->asString() == "text" &&
            block.find("text") != nullptr) {
            text += block.find("text")->asString();
        }
    }
    return text;
}

static bool findToolResult(const thinking::kernel::SessionState &state, const std::string &callId,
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

static bool allTasksDone(const thinking::kernel::SessionState &state) {
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        if (task.status != "done") return false;
    }
    return !state.tasks.empty();
}

static bool pollLiveIdle(Host &host, const std::string &root, const std::string &sessionId,
                         std::chrono::milliseconds timeout) {
    SessionStore store(root);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 10);
        if (!events) return false;
        auto ro = store.openReadOnly(sessionId);
        if (!ro) continue;
        const Json live = docOf(ro->state(), "live");
        if (live.isObject() && live.find("status") != nullptr &&
            live.find("status")->asString() == "idle" &&
            (live.find("runId") == nullptr || live.find("runId")->isNull())) {
            return true;
        }
    }
    return false;
}

static std::string findChildSession(const std::string &root, const std::string &parentId) {
    SessionStore store(root);
    auto ids = store.listSessions();
    if (!ids) return "";
    for (const auto &id : *ids) {
        if (id == parentId) continue;
        auto ro = store.openReadOnly(id);
        if (!ro) continue;
        const Json meta = docOf(ro->state(), "meta");
        const Json *parent = meta.isObject() ? meta.find("parent") : nullptr;
        if (parent != nullptr && parent->isString() && parent->asString() == parentId) return id;
    }
    return "";
}

static const RecipeRecord *latestRecipe(const thinking::kernel::SessionState &state) {
    const RecipeRecord *latest = nullptr;
    for (const auto &[id, recipe] : state.recipes) {
        (void)id;
        if (latest == nullptr || recipe.seq >= latest->seq) latest = &recipe;
    }
    return latest;
}

static void testGenerationKill(MockSseServer &server, const std::string &work,
                               const std::string &root, const std::string &exePath) {
    const std::string sessionId = createIdleSession(root, work, "auto");
    if (sessionId.empty()) return;
    writeConfig(root, sessionId, server.url("/v1/gen"));
    pid_t pid = spawnTestChild(exePath, {"prompt", root, sessionId, "GEN_KILL"});
    check(pid > 0, "chaos.gen.spawn");
    check(
        waitUntil(thinking::test::scaledTimeout(6000), [&] { return server.hits("/v1/gen") >= 1; }),
        "chaos.gen.request_started");
    check(killAndWait(pid), "chaos.gen.killed_during_generation");
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "chaos.gen.reopen_view");
    check(pollLiveIdle(*host, root, sessionId, thinking::test::scaledTimeout(12000)),
          "chaos.gen.recovered_idle");
    check(server.hits("/v1/gen") == 2, "chaos.gen.requeued_request_again");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    check(ro.has_value(), "chaos.gen.reopen_read");
    if (ro) {
        const auto &state = ro->state();
        check(lastAssistantText(state) == "gen recovered", "chaos.gen.assistant_recovered");
        bool generationDone = false;
        bool attemptIncreased = false;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.name == "generation") {
                generationDone = task.status == "done";
                attemptIncreased = task.attempt >= 2;
            }
        }
        check(generationDone && attemptIncreased, "chaos.gen.task_done_attempt_incremented");
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runId")->isNull(),
              "chaos.gen.live_idle");
        const Json inbox = docOf(state, "inbox");
        check(inbox.isArray() && inbox.asArray().size() == 1 &&
                  inbox.asArray()[0].find("state")->asString() == "delivered",
              "chaos.gen.inbox_delivered");
        const auto bodies = server.bodies("/v1/gen");
        const RecipeRecord *recipe = latestRecipe(state);
        check(bodies.size() == 2 && recipe != nullptr && recipe->bodyHash == xxh3_hex(bodies[1]),
              "chaos.gen.recovered_recipe_hash_matches_body");
    }
    check(host->shutdown().has_value(), "chaos.gen.shutdown");
}

static void testToolKill(MockSseServer &server, const std::string &work, const std::string &root,
                         const std::string &exePath) {
    std::filesystem::remove(work + "/tool-count");
    std::filesystem::remove(work + "/tool-marker");
    const std::string sessionId = createIdleSession(root, work, "auto");
    if (sessionId.empty()) return;
    writeConfig(root, sessionId, server.url("/v1/tool-kill"));
    pid_t pid = spawnTestChild(exePath, {"prompt", root, sessionId, "TOOL_KILL"});
    check(pid > 0, "chaos.tool.spawn");
    check(waitUntil(thinking::test::scaledTimeout(6000),
                    [&] { return std::filesystem::exists(work + "/tool-marker"); }),
          "chaos.tool.bash_started");
    check(killAndWait(pid), "chaos.tool.killed_during_tool");
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "chaos.tool.reopen_view");
    check(pollLiveIdle(*host, root, sessionId, thinking::test::scaledTimeout(12000)),
          "chaos.tool.recovered_idle");
    check(server.hits("/v1/tool-kill") == 2, "chaos.tool.continues_after_uncertain");
    const auto count = thinking::kernel::readWholeFile(work + "/tool-count");
    check(count.has_value() && *count == "ran\n", "chaos.tool.at_most_once_not_retried");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    check(ro.has_value(), "chaos.tool.reopen_read");
    if (ro) {
        const auto &state = ro->state();
        bool isError = false;
        std::string content;
        check(findToolResult(state, "call_bash", isError, content) && isError &&
                  content.contains("effect_uncertain"),
              "chaos.tool.uncertain_tool_result");
        check(lastAssistantText(state) == "after uncertain tool",
              "chaos.tool.assistant_after_uncertain");
        check(allTasksDone(state), "chaos.tool.all_tasks_done");
        bool toolAttempt = false;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.name == "tool" && task.status == "done" && task.attempt >= 2) {
                toolAttempt = true;
            }
        }
        check(toolAttempt, "chaos.tool.task_recovered_attempt");
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runId")->isNull() &&
                  (live.find("runFailure") == nullptr || live.find("runFailure")->isNull()),
              "chaos.tool.live_idle_no_failure");
    }
    check(host->shutdown().has_value(), "chaos.tool.shutdown");
}

static void testApprovalWaitKill(MockSseServer &server, const std::string &work,
                                 const std::string &root, const std::string &exePath) {
    std::filesystem::remove(work + "/approval-ready");
    std::filesystem::remove(work + "/approved.txt");
    const std::string sessionId = createIdleSession(root, work, "ask");
    if (sessionId.empty()) return;
    writeConfig(root, sessionId, server.url("/v1/approval-kill"));
    const std::string marker = work + "/approval-ready";
    pid_t pid = spawnTestChild(exePath, {"gate", root, sessionId, "APPROVAL_KILL", marker});
    check(pid > 0, "chaos.approval.spawn");
    check(waitUntil(thinking::test::scaledTimeout(8000),
                    [&] { return std::filesystem::exists(marker); }),
          "chaos.approval.gate_reached");
    check(killAndWait(pid), "chaos.approval.killed_while_waiting");
    SessionStore store(root);
    std::string gateKey;
    {
        auto ro = store.openReadOnly(sessionId);
        check(ro.has_value(), "chaos.approval.reopen_readonly");
        if (ro) {
            const Json live = docOf(ro->state(), "live");
            const Json *gate = live.isObject() ? live.find("pendingGate") : nullptr;
            check(gate != nullptr && gate->isObject() && gate->find("tool") != nullptr &&
                      gate->find("tool")->asString() == "Write" && gate->find("key") != nullptr &&
                      gate->find("key")->isString(),
                  "chaos.approval.gate_persisted_across_kill");
            if (gate != nullptr && gate->find("key") != nullptr) {
                gateKey = gate->find("key")->asString();
            }
        }
    }
    const auto markerText = thinking::kernel::readWholeFile(marker);
    check(markerText.has_value() && *markerText == gateKey && !gateKey.empty(),
          "chaos.approval.gate_key_stable");
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "chaos.approval.reopen_view");
    auto approved = host->submit(CommandEnvelope{
        3, "approval",
        objectOf(
            {{"session", Json(sessionId)}, {"key", Json(gateKey)}, {"decision", Json("allow")}})});
    check(approved.has_value(), "chaos.approval.approve_after_restart");
    check(pollLiveIdle(*host, root, sessionId, thinking::test::scaledTimeout(12000)),
          "chaos.approval.recovered_idle");
    check(std::filesystem::exists(work + "/approved.txt"), "chaos.approval.tool_executed");
    const auto approvedContent = thinking::kernel::readWholeFile(work + "/approved.txt");
    check(approvedContent.has_value() && *approvedContent == "approved-by-e2e",
          "chaos.approval.tool_content");
    check(server.hits("/v1/approval-kill") == 2, "chaos.approval.two_requests");
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        check(lastAssistantText(state) == "approval recovered",
              "chaos.approval.assistant_after_approve");
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("pendingGate") == nullptr,
              "chaos.approval.live_gate_cleared");
        check(allTasksDone(state), "chaos.approval.all_tasks_done");
    }
    check(host->shutdown().has_value(), "chaos.approval.shutdown");
}

static void testSubagentKill(MockSseServer &server, const std::string &work,
                             const std::string &root, const std::string &exePath) {
    const std::string sessionId = createIdleSession(root, work, "auto");
    if (sessionId.empty()) return;
    writeConfig(root, sessionId, server.url("/v1/sub"));
    pid_t pid = spawnTestChild(exePath, {"prompt", root, sessionId, "SUBAGENT_KILL"});
    check(pid > 0, "chaos.subagent.spawn");
    check(waitUntil(thinking::test::scaledTimeout(8000),
                    [&] { return server.childHits("/v1/sub") >= 1; }),
          "chaos.subagent.child_request_started");
    check(killAndWait(pid), "chaos.subagent.killed_during_subagent");
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "chaos.subagent.reopen_view");
    SessionStore store(root);
    std::string childId = findChildSession(root, sessionId);
    check(!childId.empty(), "chaos.subagent.child_session_exists");
    if (childId.empty()) return;
    check(waitUntil(thinking::test::scaledTimeout(12000),
                    [&] {
                        auto events = host->poll(32, 5);
                        return events.has_value() && server.childHits("/v1/sub") >= 2;
                    }),
          "chaos.subagent.child_request_recovered");
    bool allGood = false;
    std::string childText;
    bool parentSignalOk = false;
    std::string parentSignalText;
    bool parentTaskDone = false;
    bool parentAssistantDone = false;
    std::string parentAssistant;
    const bool converged = waitUntil(thinking::test::scaledTimeout(12000), [&] {
        auto events = host->poll(32, 5);
        if (!events) return false;
        auto childRo = store.openReadOnly(childId);
        auto parentRo = store.openReadOnly(sessionId);
        if (!childRo || !parentRo) return false;
        const Json childLive = docOf(childRo->state(), "live");
        childText = lastAssistantText(childRo->state());
        const bool childIdle =
            childLive.isObject() && childLive.find("status") != nullptr &&
            childLive.find("status")->asString() == "idle" &&
            (childLive.find("runId") == nullptr || childLive.find("runId")->isNull());
        const Json signalKeyId = Json("subagent:" + childId);
        const auto signalIt = parentRo->state().signals.find(signalKeyId.asString());
        if (signalIt != parentRo->state().signals.end()) {
            parentSignalOk = true;
            const Json *text = signalIt->second.value.find("text");
            if (text != nullptr && text->isString()) parentSignalText = text->asString();
        }
        for (const auto &[id, task] : parentRo->state().tasks) {
            (void)id;
            if (task.name == "subagent" && task.status == "done" && task.result.has_value()) {
                parentTaskDone = true;
            }
        }
        const Json parentLive = docOf(parentRo->state(), "live");
        const bool parentIdle =
            parentLive.isObject() && parentLive.find("status") != nullptr &&
            parentLive.find("status")->asString() == "idle" &&
            (parentLive.find("runId") == nullptr || parentLive.find("runId")->isNull());
        parentAssistant = lastAssistantText(parentRo->state());
        parentAssistantDone = parentAssistant == "parent background done";
        allGood = childIdle && parentSignalOk && parentTaskDone && parentIdle &&
                  parentAssistantDone && childText == "subagent recovered";
        return allGood;
    });
    check(converged && allGood, "chaos.subagent.both_sessions_converged");
    check(server.childHits("/v1/sub") == 2, "chaos.subagent.two_child_requests");
    check(childText == "subagent recovered", "chaos.subagent.child_assistant");
    check(parentSignalOk && parentSignalText == "subagent recovered",
          "chaos.subagent.parent_signal_result");
    check(parentTaskDone, "chaos.subagent.parent_background_task_done");
    check(parentAssistant == "parent background done", "chaos.subagent.parent_assistant");
    check(host->shutdown().has_value(), "chaos.subagent.shutdown");
}

static void testCodemodeKill(MockSseServer &server, const std::string &work,
                             const std::string &root, const std::string &exePath) {
    std::filesystem::remove(work + "/cm-count");
    std::filesystem::remove(work + "/cm-marker");
    const std::string sessionId = createIdleSession(root, work, "auto");
    if (sessionId.empty()) return;
    writeConfig(root, sessionId, server.url("/v1/codemode"));
    pid_t pid = spawnTestChild(exePath, {"prompt", root, sessionId, "CODEMODE_KILL"});
    check(pid > 0, "chaos.codemode.spawn");
    check(waitUntil(thinking::test::scaledTimeout(8000),
                    [&] { return std::filesystem::exists(work + "/cm-marker"); }),
          "chaos.codemode.nested_bash_started");
    check(killAndWait(pid), "chaos.codemode.killed_during_codemode");
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "chaos.codemode.reopen_view");
    check(pollLiveIdle(*host, root, sessionId, thinking::test::scaledTimeout(12000)),
          "chaos.codemode.recovered_idle");
    check(server.hits("/v1/codemode") == 2, "chaos.codemode.two_requests");
    const auto count = thinking::kernel::readWholeFile(work + "/cm-count");
    check(count.has_value() && *count == "ran\n", "chaos.codemode.nested_at_most_once_not_retried");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        bool isError = false;
        std::string content;
        check(findToolResult(state, "call_cm", isError, content) && !isError &&
                  content.contains("cm:effect_uncertain:true"),
              "chaos.codemode.uncertain_output");
        bool nestedUncertain = false;
        for (const auto &[key, record] : state.effects) {
            if (key.contains("#0") && record.result.has_value() && record.result->uncertain) {
                nestedUncertain = true;
            }
        }
        check(nestedUncertain, "chaos.codemode.nested_effect_uncertain_recorded");
        check(lastAssistantText(state) == "after codemode uncertain",
              "chaos.codemode.assistant_after_uncertain");
        check(allTasksDone(state), "chaos.codemode.all_tasks_done");
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runId")->isNull() &&
                  (live.find("runFailure") == nullptr || live.find("runFailure")->isNull()),
              "chaos.codemode.live_idle_no_failure");
    }
    check(host->shutdown().has_value(), "chaos.codemode.shutdown");
}

int main(int argc, char **argv) {
    if (argc >= 6 && std::string(argv[1]) == "--chaos-child") {
        const std::string mode = argv[2];
        const std::string root = argv[3];
        const std::string sessionId = argv[4];
        const std::string text = argv[5];
        const std::string marker = argc > 6 ? argv[6] : "";
        if (mode == "prompt") {
            childRunPrompt(root, sessionId, text);
        } else if (mode == "gate") {
            childPromptUntilGate(root, sessionId, text, marker);
        }
        return 3;
    }
    const std::string exePath = executablePath(argc > 0 ? argv[0] : nullptr);
    check(!exePath.empty(), "chaos.test.executable_path");
    const auto base = std::filesystem::temp_directory_path() / "thinking-chaos-restart-test";
    std::filesystem::remove_all(base);
    const std::string work = base.string() + "/work";
    std::filesystem::create_directories(work);
    MockSseServer server(work);
    auto rootFor = [&base](const char *name) {
        const std::string root = base.string() + "/sessions/" + name;
        std::filesystem::create_directories(root);
        return root;
    };
    testGenerationKill(server, work, rootFor("gen"), exePath);
    testToolKill(server, work, rootFor("tool"), exePath);
    testApprovalWaitKill(server, work, rootFor("approval"), exePath);
    testSubagentKill(server, work, rootFor("subagent"), exePath);
    testCodemodeKill(server, work, rootFor("codemode"), exePath);
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
