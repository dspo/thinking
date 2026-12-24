#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/hash.h"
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
using thinking::kernel::arrayOf;
using thinking::kernel::DocOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::SessionStore;
using thinking::kernel::TaskOp;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string sseEvent(const std::string &event, const std::string &data) {
    return "event: " + event + "\ndata: " + data + "\n\n";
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
              "generation.mock.bind");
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
        std::scoped_lock lock(hitsMutex);
        const auto it = hitsMap.find(path);
        return it == hitsMap.end() ? 0 : it->second;
    }

    std::string lastBody(const std::string &path) {
        std::scoped_lock lock(hitsMutex);
        const auto it = bodies.find(path);
        return it == bodies.end() ? "" : it->second;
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
        {
            std::scoped_lock lock(hitsMutex);
            hitsMap[path] += 1;
            bodies[path] = body;
        }
        if (path == "/v1/messages") {
            sendAll(
                fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
            const std::string stream =
                sseEvent(
                    "message_start",
                    R"({"type":"message_start","message":{"id":"msg_1","model":"mock-model","usage":{"input_tokens":10,"cache_read_input_tokens":3,"cache_creation_input_tokens":4}}})") +
                sseEvent(
                    "content_block_start",
                    R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})") +
                sseEvent(
                    "content_block_delta",
                    R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Hello "}})") +
                sseEvent(
                    "content_block_delta",
                    R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"from mock"}})") +
                sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
                sseEvent(
                    "message_delta",
                    R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":5}})") +
                sseEvent("message_stop", R"({"type":"message_stop"})");
            for (std::size_t pos = 0; pos < stream.size(); pos += 41) {
                sendAll(fd, stream.substr(pos, 41));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } else if (path == "/status500") {
            const std::string responseBody = R"({"error":{"message":"server down"}})";
            sendAll(fd,
                    "HTTP/1.1 500 Internal Server Error\r\nContent-Type: "
                    "application/json\r\nContent-Length: " +
                        std::to_string(responseBody.size()) + "\r\nConnection: close\r\n\r\n" +
                        responseBody);
        } else {
            sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::mutex hitsMutex;
    std::map<std::string, int> hitsMap;
    std::map<std::string, std::string> bodies;
};

struct CollectedEvents {
    std::vector<Json> all;
};

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

static std::unique_ptr<Host> makeHost(const std::string &root, const std::string &manifest) {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifest;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    check(host.has_value(), "generation.host_create");
    if (!host) std::printf("host create error: %s\n", host.error().message.c_str());
    return host ? std::move(*host) : nullptr;
}

static std::string createSession(Host &host, const std::string &cwd) {
    auto created = host.submit(CommandEnvelope{
        1, "createSession", objectOf({{"cwd", Json(cwd)}, {"title", Json("Gen Test")}})});
    if (!created) return "";
    return created->find("sessionId")->asString();
}

static void writeLlmConfig(const std::string &root, const std::string &sessionId,
                           const std::string &url, const std::string &wire = "anthropic-messages") {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    check(session.has_value(), "generation.open_session_for_config");
    if (!session) return;
    auto committed = session->commit(
        {Op{DocOp{"x.generation.llm", 1, objectOf({{"url", Json(url)}, {"wire", Json(wire)}})}}});
    check(committed.has_value(), "generation.write_llm_config");
}

static bool hasIdleLiveCommit(const Json &event) {
    if (!event.isObject() || event.find("type") == nullptr ||
        event.find("type")->asString() != "view.commit") {
        return false;
    }
    const Json *docs = event.find("docs");
    if (docs == nullptr || !docs->isArray()) return false;
    return std::ranges::any_of(docs->asArray(), [](const Json &change) {
        if (!change.isObject() || change.find("name") == nullptr ||
            !change.find("name")->isString() || change.find("name")->asString() != "live") {
            return false;
        }
        const Json *value = change.find("value");
        return value != nullptr && value->isObject() && value->find("status") != nullptr &&
               value->find("status")->asString() == "idle" &&
               (value->find("runId") == nullptr || value->find("runId")->isNull());
    });
}

static bool pollUntilIdle(Host &host, CollectedEvents &collected,
                          std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 20);
        if (!events) return false;
        bool idle = false;
        for (const auto &event : *events) {
            collected.all.push_back(event);
            if (hasIdleLiveCommit(event)) idle = true;
        }
        if (idle) return true;
    }
    return false;
}

static void drain(Host &host, CollectedEvents &collected) {
    for (;;) {
        auto events = host.poll(128, 0);
        if (!events || events->empty()) break;
        for (const auto &event : *events) collected.all.push_back(event);
    }
}

static Json docValue(const thinking::kernel::SessionState &state, const std::string &name) {
    const auto it = state.docs.find(name);
    if (it == state.docs.end()) return Json(nullptr);
    return it->second.value;
}

static std::vector<Json> entriesOfKind(const thinking::kernel::SessionState &state,
                                       const std::string &kind) {
    std::vector<Json> result;
    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it != state.entries.end() && it->second.kind == kind) {
            result.push_back(it->second.body);
        }
    }
    return result;
}

static bool eventsHaveLivePatch(const CollectedEvents &collected, std::string &appended) {
    bool found = false;
    std::string prefix;
    for (const auto &event : collected.all) {
        if (event.find("type") == nullptr || !event.find("type")->isString() ||
            event.find("type")->asString() != "live.patch") {
            continue;
        }
        const Json *committed = event.find("committed");
        if (committed == nullptr || !committed->isBool() || committed->asBool()) continue;
        const Json *deltas = event.find("deltas");
        if (deltas == nullptr || !deltas->isArray()) continue;
        for (const auto &delta : deltas->asArray()) {
            const Json *target = delta.find("target");
            const Json *append = delta.find("append");
            if (target == nullptr || !target->isString() || append == nullptr ||
                !append->isString()) {
                continue;
            }
            if (!target->asString().starts_with("partial:run-")) continue;
            if (prefix.empty()) prefix = target->asString();
            if (target->asString() != prefix) continue;
            appended += append->asString();
            found = true;
        }
    }
    return found;
}

static void testBasicGeneration(MockSseServer &server) {
    const auto rootPath = std::filesystem::temp_directory_path() / "thinking-gen-basic";
    std::filesystem::remove_all(rootPath);
    const std::string root = rootPath.string();
    const std::string manifest = manifestPath();
    std::string sessionId;
    {
        auto setupHost = makeHost(root, manifest);
        if (!setupHost) return;
        sessionId = createSession(*setupHost, root);
        check(!sessionId.empty(), "generation.setup_session");
        auto shutdown = setupHost->shutdown();
        check(shutdown.has_value(), "generation.setup_shutdown");
    }
    if (sessionId.empty()) return;
    writeLlmConfig(root, sessionId, server.url("/v1/messages"));

    auto host = makeHost(root, manifest);
    if (!host) return;
    auto view = host->submit(CommandEnvelope{
        2, "openView",
        objectOf({{"session", Json(sessionId)}, {"window", objectOf({{"max", Json(50)}})}})});
    check(view.has_value(), "generation.open_view_before_input");
    const std::string viewId = view ? view->find("viewId")->asString() : "";
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("hello basic")},
                                                        {"mode", Json("prompt")}})});
    check(
        input.has_value() && input->find("queued")->asBool() && input->find("inboxId")->isString(),
        "generation.send_input_queued");
    CollectedEvents collected;
    const bool idle = pollUntilIdle(*host, collected, thinking::test::scaledTimeout(4000));
    check(idle, "generation.live_patch_and_commit_to_idle");
    drain(*host, collected);

    std::string appended;
    check(eventsHaveLivePatch(collected, appended) && appended.contains("Hello ") &&
              appended.contains("from mock"),
          "generation.live_patch_streaming_text_uncommitted");
    check(eventsHaveLivePatch(collected, appended), "generation.live_patch_flux");

    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    check(ro.has_value(), "generation.reopen_state");
    if (ro) {
        const auto &state = ro->state();
        const auto assistants = entriesOfKind(state, "assistant");
        check(assistants.size() == 1, "generation.assistant_entry_written");
        if (!assistants.empty()) {
            const Json &body = assistants[0];
            const Json *blocks = body.find("message")->find("content");
            check(blocks != nullptr && blocks->isArray() && blocks->asArray().size() == 1 &&
                      blocks->asArray()[0].find("type")->asString() == "text" &&
                      blocks->asArray()[0].find("text")->asString() == "Hello from mock",
                  "generation.assistant_blocks_text");
            check(body.find("stopReason") != nullptr &&
                      body.find("stopReason")->asString() == "end_turn",
                  "generation.assistant_stop_reason");
        }
        const auto users = entriesOfKind(state, "user");
        check(users.size() == 1 &&
                  users[0].find("message")->find("content")->asString() == "hello basic",
              "generation.user_entry_delivered");
        const Json usage = docValue(state, "usage");
        check(usage.isObject() && usage.find("input")->asInt() == 10 &&
                  usage.find("output")->asInt() == 5 && usage.find("cacheRead")->asInt() == 3 &&
                  usage.find("cacheWrite")->asInt() == 4,
              "generation.usage_accumulated");
        const Json live = docValue(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runId")->isNull(),
              "generation.live_idle_run_cleared");
        const Json inbox = docValue(state, "inbox");
        check(inbox.isArray() && inbox.asArray().size() == 1 &&
                  inbox.asArray()[0].find("state")->asString() == "delivered",
              "generation.inbox_delivered");
        const Json prompt = docValue(state, "prompt");
        check(prompt.isObject() && prompt.find("recipeId") != nullptr &&
                  prompt.find("sections")->isArray(),
              "generation.prompt_doc_written");
        check(state.tasks.contains(thinking::kernel::taskId(6, 0)) || !state.tasks.empty(),
              "generation.task_created");
        bool foundDoneTask = false;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.name == "generation" && task.version == "1.0.0" && task.status == "done") {
                foundDoneTask = true;
            }
        }
        check(foundDoneTask, "generation.root_task_done");
        // 日志中没有 live patch entry（流式草稿不落盘）。
        bool leakedPartial = false;
        for (const auto &[id, entry] : state.entries) {
            (void)id;
            if (thinking::kernel::canonical(entry.body).contains("partial:")) leakedPartial = true;
        }
        check(!leakedPartial, "generation.live_patch_not_committed");
        // I4：recipe bodyHash 与实际 HTTP 请求 body 的 xxh3_64 一致。
        bool foundRecipe = false;
        for (const auto &[id, recipe] : state.recipes) {
            (void)id;
            foundRecipe = true;
            const std::string body = server.lastBody("/v1/messages");
            check(body.contains("hello basic") && body.contains("\"stream\":true"),
                  "generation.request_body_shape");
            check(recipe.bodyHash == thinking::kernel::xxh3_hex(body),
                  "generation.recipe_body_hash_matches_request");
        }
        check(foundRecipe, "generation.recipe_recorded");
        check(server.hits("/v1/messages") == 1, "generation.single_llm_request");
        const Json wake = *host->submit(
            CommandEnvelope{4, "wakeState", objectOf({{"session", Json(sessionId)}})});
        check(!wake.find("active")->asBool() && wake.find("at")->isNull(),
              "generation.wake_idle_after_done");
    }
    (void)viewId;
    check(host->shutdown().has_value(), "generation.shutdown");
    std::filesystem::remove_all(rootPath);
}

static void testModelError(MockSseServer &server) {
    const auto rootPath = std::filesystem::temp_directory_path() / "thinking-gen-error";
    std::filesystem::remove_all(rootPath);
    const std::string root = rootPath.string();
    const std::string manifest = manifestPath();
    std::string sessionId;
    {
        auto setupHost = makeHost(root, manifest);
        if (!setupHost) return;
        sessionId = createSession(*setupHost, root);
        auto shutdown = setupHost->shutdown();
        check(shutdown.has_value(), "generation.error_setup_shutdown");
    }
    writeLlmConfig(root, sessionId, server.url("/status500"));
    auto host = makeHost(root, manifest);
    if (!host) return;
    auto view =
        host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})});
    check(view.has_value(), "generation.error_open_view");
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(sessionId)},
                                                        {"text", Json("fail please")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value() && input->find("queued")->asBool(), "generation.error_send_input");
    CollectedEvents collected;
    const bool idle = pollUntilIdle(*host, collected, thinking::test::scaledTimeout(4000));
    check(idle, "generation.model_error_commits_idle");
    drain(*host, collected);
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        const Json live = docValue(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runId")->isNull() && live.find("runFailure") != nullptr &&
                  live.find("runFailure")->asString() == "model_error",
              "generation.model_error_run_failure");
        check(entriesOfKind(state, "assistant").empty(), "generation.model_error_no_assistant");
        bool failedTask = false;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.name == "generation" && task.status == "failed") failedTask = true;
        }
        check(failedTask, "generation.model_error_task_failed");
    }
    check(host->shutdown().has_value(), "generation.shutdown");
    std::filesystem::remove_all(rootPath);
}

static void testRestartMidRunRecovery(MockSseServer &server) {
    const auto rootPath = std::filesystem::temp_directory_path() / "thinking-gen-recovery";
    std::filesystem::remove_all(rootPath);
    const std::string root = rootPath.string();
    const std::string manifest = manifestPath();
    std::string sessionId;
    {
        auto setupHost = makeHost(root, manifest);
        if (!setupHost) return;
        sessionId = createSession(*setupHost, root);
        auto shutdown = setupHost->shutdown();
        check(shutdown.has_value(), "generation.recovery_setup_shutdown");
    }
    {
        SessionStore store(root);
        auto session = store.openWritable(sessionId);
        check(session.has_value(), "generation.recovery_open_writable");
        if (session) {
            const std::uint64_t createSeq = session->state().seq + 1;
            const std::string taskId = thinking::kernel::taskId(createSeq, 0);
            TaskOp createTask;
            createTask.type = "create";
            createTask.id = taskId;
            createTask.name = "generation";
            createTask.version = "1.0.0";
            createTask.phase = "prepare";
            Json::Array inbox = {objectOf({{"id", Json("inbox-1")},
                                           {"kind", Json("prompt")},
                                           {"content", Json("recover me")},
                                           {"seq", Json(static_cast<std::int64_t>(createSeq))},
                                           {"state", Json("queued")}})};
            auto committed =
                session->commit({Op{DocOp{"x.generation.llm", 1,
                                          objectOf({{"url", Json(server.url("/v1/messages"))},
                                                    {"wire", Json("anthropic-messages")}})}},
                                 Op{DocOp{"inbox", 1, Json(std::move(inbox))}}, Op{createTask}});
            check(committed.has_value(), "generation.recovery_fixture_create");
            TaskOp start;
            start.type = "start";
            start.id = taskId;
            auto started = session->commit({Op{start}});
            check(started.has_value(), "generation.recovery_fixture_start_running");
        }
    }
    auto host = makeHost(root, manifest);
    if (!host) return;
    auto view =
        host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})});
    check(view.has_value(), "generation.recovery_open_view");
    CollectedEvents collected;
    const bool idle = pollUntilIdle(*host, collected, thinking::test::scaledTimeout(4000));
    check(idle, "generation.recovery_requeued_and_completed");
    drain(*host, collected);
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        bool taskDone = false;
        bool attemptsRecovered = false;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.name == "generation") {
                taskDone = task.status == "done";
                attemptsRecovered = task.attempt >= 2;
            }
        }
        check(taskDone, "generation.recovery_task_done");
        check(attemptsRecovered, "generation.recovery_attempt_incremented");
        const auto assistants = entriesOfKind(state, "assistant");
        check(assistants.size() == 1, "generation.recovery_assistant_written");
        if (!assistants.empty()) {
            const Json &content = *assistants[0].find("message")->find("content");
            check(content.asArray()[0].find("text")->asString() == "Hello from mock",
                  "generation.recovery_assistant_text");
        }
        const Json live = docValue(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runId")->isNull(),
              "generation.recovery_live_idle");
        const Json inbox = docValue(state, "inbox");
        check(inbox.isArray() && inbox.asArray()[0].find("state")->asString() == "delivered",
              "generation.recovery_inbox_delivered");
    }
    check(host->shutdown().has_value(), "generation.shutdown");
    std::filesystem::remove_all(rootPath);
}

int main() {
    ::setenv("THINKING_VIRTUAL_TIME", "1", 1);
    MockSseServer server;
    testBasicGeneration(server);
    testModelError(server);
    testRestartMidRunRecovery(server);
    return g_fail == 0 ? 0 : 1;
}
