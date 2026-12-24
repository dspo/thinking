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
#include "kernel/recipe/projection.h"
#include "kernel/signal/sha256.h"
#include "kernel/state/fold.h"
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
              "compaction.mock.bind");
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

    std::string summaryBody(const std::string &path, int index) {
        std::scoped_lock lock(mutex);
        const auto it = summaryBodies.find(path);
        if (it == summaryBodies.end() || index < 0 ||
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
        const bool isSummary =
            body.contains("You compress conversations into structured summaries");
        {
            std::scoped_lock lock(mutex);
            hitsMap[path] += 1;
            if (isSummary) {
                summaryHitsMap[path] += 1;
                summaryBodies[path].push_back(body);
            }
        }
        if (path == "/v1/failcompact" && isSummary) {
            const std::string responseBody = R"({"error":{"message":"summary failed"}})";
            sendAll(fd,
                    "HTTP/1.1 500 Internal Server Error\r\nContent-Type: "
                    "application/json\r\nContent-Length: " +
                        std::to_string(responseBody.size()) + "\r\nConnection: close\r\n\r\n" +
                        responseBody);
            return;
        }
        std::string text = "unexpected";
        if (path == "/v1/compact")
            text = isSummary ? "SUMMARY_OK" : "answer after compact";
        else if (path == "/v1/failcompact")
            text = "answer after failures";
        else if (path == "/v1/rapid")
            text = isSummary ? "SUMMARY" : "answer rapid";
        else if (path == "/v1/micro")
            text = "answer micro";
        else if (path == "/v1/manual")
            text = "MANUAL SUMMARY";
        sendAll(fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
        const std::string stream = textStream(text);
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
    std::map<std::string, int> hitsMap;
    std::map<std::string, int> summaryHitsMap;
    std::map<std::string, std::vector<std::string>> summaryBodies;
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
        check(false, "compaction.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

struct SessionFixture {
    std::string sessionId;
    std::string fixtureEntryId;
    std::string c2EntryId;
    std::string c0EntryId;
    std::string c1EntryId;
};

static std::string createIdleSession(const std::string &root, const std::string &cwd) {
    auto host = makeHost(root);
    if (!host) return "";
    auto created = host->submit(CommandEnvelope{1, "createSession",
                                                objectOf({{"cwd", Json(cwd)},
                                                          {"title", Json("Compaction Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")},
                                                          {"approvalMode", Json("auto")}})});
    if (!created) {
        check(false, "compaction.create_session");
        return "";
    }
    const std::string sessionId = created->find("sessionId")->asString();
    check(host->shutdown().has_value(), "compaction.setup_shutdown");
    return sessionId;
}

static Json userBody(const std::string &text) {
    return objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
}

static Json toolUseAssistantBody(const std::string &callId) {
    return objectOf(
        {{"message", objectOf({{"role", Json("assistant")},
                               {"content", arrayOf({objectOf({{"type", Json("tool_use")},
                                                              {"id", Json(callId)},
                                                              {"name", Json("Read")},
                                                              {"input", Json::object()}})})}})}});
}

static SessionFixture prepareAutoSession(const std::string &root, const std::string &work,
                                         const std::string &url, Json compactionCfg,
                                         bool withFixtureEntry) {
    SessionFixture fixture;
    fixture.sessionId = createIdleSession(root, work);
    if (fixture.sessionId.empty()) return fixture;
    SessionStore store(root);
    {
        auto session = store.openWritable(fixture.sessionId);
        if (!session) {
            check(false, "compaction.fixture_open");
            return fixture;
        }
        std::vector<Op> ops;
        ops.emplace_back(
            DocOp{"x.generation.llm", 1,
                  objectOf({{"url", Json(url)}, {"wire", Json("anthropic-messages")}})});
        ops.emplace_back(DocOp{"x.compaction", 1, std::move(compactionCfg)});
        if (withFixtureEntry) {
            EntryOp entry;
            entry.kind = "user";
            entry.body = userBody(std::string(2000, 'x'));
            ops.emplace_back(entry);
        }
        auto committed = session->commit(std::move(ops));
        check(committed.has_value(), "compaction.fixture_commit");
        if (committed) {
            // fixture entry is last user entry if created.
            if (withFixtureEntry) fixture.fixtureEntryId = "e-2-0";
        }
    }
    return fixture;
}

static bool pollLive(Host &host, bool (*predicate)(const Json &),
                     std::chrono::milliseconds timeout) {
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
            if (event.find("type") == nullptr || !event.find("type")->isString() ||
                event.find("type")->asString() != "view.commit") {
                continue;
            }
            const Json *docs = event.find("docs");
            if (docs == nullptr || !docs->isArray()) continue;
            for (const auto &change : docs->asArray()) {
                if (change.find("name") != nullptr && change.find("name")->isString() &&
                    change.find("name")->asString() == "live") {
                    const Json *value = change.find("value");
                    if (value != nullptr && value->isObject() && predicate(*value)) return true;
                }
            }
        }
    }
    return false;
}

static bool liveIdle(const Json &live) {
    return live.find("status") != nullptr && live.find("status")->isString() &&
           live.find("status")->asString() == "idle" &&
           (live.find("runId") == nullptr || live.find("runId")->isNull());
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

static int countTasks(const thinking::kernel::SessionState &state, const std::string &name,
                      const std::string &status = "") {
    int count = 0;
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        if (task.name == name && (status.empty() || task.status == status)) ++count;
    }
    return count;
}

static bool hasObservedEvent(const std::string &type) {
    return std::ranges::any_of(gObservedEvents, [&type](const Json &event) {
        return event.find("name") != nullptr && event.find("name")->isString() &&
               event.find("name")->asString() == type;
    });
}

static std::string lastAssistantText(const thinking::kernel::SessionState &state) {
    const auto assistants = entriesByKind(state, "assistant");
    if (assistants.empty()) return "";
    const Json *message = assistants.back().find("message");
    const Json *content = message != nullptr ? message->find("content") : nullptr;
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

static void testAutoCompactionSuccess(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-compaction-auto";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    auto fixture = prepareAutoSession(root, work, server.url("/v1/compact"),
                                      objectOf({{"autoCompactThreshold", Json(100)}}), true);
    if (fixture.sessionId.empty()) return;
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(
                  CommandEnvelope{2, "openView", objectOf({{"session", Json(fixture.sessionId)}})})
              .has_value(),
          "compaction.auto_open_view");
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(fixture.sessionId)},
                                                        {"text", Json("compact me")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value(), "compaction.auto_send_input");
    check(pollLive(*host, liveIdle, thinking::test::scaledTimeout(8000)),
          "compaction.auto_finishes_idle");
    check(server.summaryHits("/v1/compact") == 1, "compaction.auto_one_summary_request");
    const std::string summaryBody = server.summaryBody("/v1/compact", 0);
    check(summaryBody.contains("You compress conversations into structured summaries") &&
              summaryBody.contains("You are compacting a conversation"),
          "compaction.auto_summary_prompts_in_request");
    SessionStore store(root);
    auto ro = store.openReadOnly(fixture.sessionId);
    check(ro.has_value(), "compaction.auto_reopen");
    if (ro) {
        const auto &state = ro->state();
        const auto compactions = entriesByKind(state, "compaction");
        check(compactions.size() == 1, "compaction.auto_entry_written");
        if (!compactions.empty()) {
            check(compactions[0].find("summary")->asString() == "SUMMARY_OK" &&
                      compactions[0].find("head")->isString() &&
                      state.entries.contains(compactions[0].find("head")->asString()),
                  "compaction.auto_summary_and_head");
            check(compactions[0].find("tokensBefore")->asInt() >
                      compactions[0].find("tokensAfter")->asInt(),
                  "compaction.auto_tokens_reduced_fields");
        }
        check(countTasks(state, "compact", "done") == 1, "compaction.auto_compact_task_done");
        check(countTasks(state, "generation", "done") == 1, "compaction.auto_generation_done");
        check(lastAssistantText(state) == "answer after compact",
              "compaction.auto_answer_after_compact");
        const Json live = docOf(state, "live");
        check(live.isObject() && live.find("status")->asString() == "idle" &&
                  live.find("runId")->isNull(),
              "compaction.auto_live_idle");
        // cacheRetention none：摘要请求不带缓存断点字段。
        check(!summaryBody.contains("cache_control"), "compaction.auto_cache_retention_none");
        auto projection = thinking::kernel::activeTranscript(state);
        check(projection.has_value() && projection->compaction.has_value() &&
                  projection->compaction->summary == "SUMMARY_OK" &&
                  projection->entries.size() < state.entries.size(),
              "compaction.auto_context_projection_shrinks");
    }
    check(host->shutdown().has_value(), "compaction.auto_shutdown");
    std::filesystem::remove_all(base);
}

static void testFailureFuseAndNextRunReset(MockSseServer &server) {
    gObservedEvents.clear();
    const auto base = std::filesystem::temp_directory_path() / "thinking-compaction-fuse";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    auto fixture = prepareAutoSession(root, work, server.url("/v1/failcompact"),
                                      objectOf({{"autoCompactThreshold", Json(100)}}), true);
    if (fixture.sessionId.empty()) return;
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(
                  CommandEnvelope{2, "openView", objectOf({{"session", Json(fixture.sessionId)}})})
              .has_value(),
          "compaction.fuse_open_view");
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(fixture.sessionId)},
                                                        {"text", Json("fail compact")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value(), "compaction.fuse_send_input");
    check(pollLive(*host, liveIdle, thinking::test::scaledTimeout(8000)),
          "compaction.fuse_finishes_idle");
    check(server.summaryHits("/v1/failcompact") == 3, "compaction.fuse_three_failed_attempts");
    SessionStore store(root);
    {
        auto ro = store.openReadOnly(fixture.sessionId);
        if (ro) {
            const auto &state = ro->state();
            check(entriesByKind(state, "compaction").empty(),
                  "compaction.fuse_no_compaction_entry");
            check(countTasks(state, "compact", "failed") == 3,
                  "compaction.fuse_three_failed_tasks");
            const Json live = docOf(state, "live");
            const Json *compaction = live.isObject() ? live.find("compaction") : nullptr;
            check(compaction != nullptr && compaction->isObject() &&
                      compaction->find("disabledByFailures") != nullptr &&
                      compaction->find("disabledByFailures")->asBool() &&
                      compaction->find("consecutiveFailures")->asInt() == 3,
                  "compaction.fuse_live_guard");
            check(hasObservedEvent("compaction_disabled"), "compaction.fuse_disabled_event");
            check(lastAssistantText(state) == "answer after failures",
                  "compaction.fuse_main_request_still_runs");
            check(countTasks(state, "generation", "done") == 1, "compaction.fuse_generation_done");
        }
    }
    for (;;) {
        auto drained = host->poll(128, 0);
        if (!drained || drained->empty()) break;
    }
    auto second = host->submit(CommandEnvelope{4, "sendInput",
                                               objectOf({{"session", Json(fixture.sessionId)},
                                                         {"text", Json("second run")},
                                                         {"mode", Json("prompt")}})});
    check(second.has_value(), "compaction.fuse_second_run_send");
    check(pollLive(*host, liveIdle, thinking::test::scaledTimeout(8000)),
          "compaction.fuse_second_run_idle");
    check(server.summaryHits("/v1/failcompact") == 6,
          "compaction.fuse_next_run_resets_guard_and_retries");
    auto ro = store.openReadOnly(fixture.sessionId);
    if (ro) {
        check(countTasks(ro->state(), "generation", "done") == 2,
              "compaction.fuse_second_generation_done");
        check(countTasks(ro->state(), "compact", "failed") == 6,
              "compaction.fuse_second_run_six_failed_tasks");
    }
    check(host->shutdown().has_value(), "compaction.fuse_shutdown");
    std::filesystem::remove_all(base);
}

static void testRapidRefillFuse(MockSseServer &server) {
    gObservedEvents.clear();
    const auto base = std::filesystem::temp_directory_path() / "thinking-compaction-rapid";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    auto fixture = prepareAutoSession(root, work, server.url("/v1/rapid"),
                                      objectOf({{"autoCompactThreshold", Json(0)}}), false);
    if (fixture.sessionId.empty()) return;
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(
                  CommandEnvelope{2, "openView", objectOf({{"session", Json(fixture.sessionId)}})})
              .has_value(),
          "compaction.rapid_open_view");
    auto input = host->submit(CommandEnvelope{3, "sendInput",
                                              objectOf({{"session", Json(fixture.sessionId)},
                                                        {"text", Json("rapid")},
                                                        {"mode", Json("prompt")}})});
    check(input.has_value(), "compaction.rapid_send_input");
    check(pollLive(*host, liveIdle, thinking::test::scaledTimeout(8000)),
          "compaction.rapid_finishes_idle");
    check(server.summaryHits("/v1/rapid") == 3, "compaction.rapid_three_compactions");
    SessionStore store(root);
    auto ro = store.openReadOnly(fixture.sessionId);
    if (ro) {
        const auto &state = ro->state();
        check(entriesByKind(state, "compaction").size() == 3, "compaction.rapid_three_entries");
        check(countTasks(state, "compact", "done") == 3, "compaction.rapid_three_tasks");
        check(hasObservedEvent("compaction_disabled"), "compaction.rapid_disabled_event");
        const Json live = docOf(state, "live");
        const Json *compaction = live.isObject() ? live.find("compaction") : nullptr;
        check(compaction != nullptr && compaction->isObject() &&
                  compaction->find("disabledByFailures")->asBool() &&
                  compaction->find("consecutiveRapidRefills")->asInt() == 3,
              "compaction.rapid_live_guard");
        check(lastAssistantText(state) == "answer rapid", "compaction.rapid_main_runs_after_fuse");
        check(countTasks(state, "generation", "done") == 1, "compaction.rapid_generation_done");
    }
    check(host->shutdown().has_value(), "compaction.rapid_shutdown");
    std::filesystem::remove_all(base);
}

static void testMicrocompact(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-compaction-micro";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    const std::string sessionId = createIdleSession(root, work);
    if (sessionId.empty()) return;
    SessionFixture fixture;
    fixture.sessionId = sessionId;
    {
        SessionStore store(root);
        auto session = store.openWritable(sessionId);
        if (!session) return;
        std::vector<Op> ops;
        ops.emplace_back(DocOp{"x.generation.llm", 1,
                               objectOf({{"url", Json(server.url("/v1/micro"))},
                                         {"wire", Json("anthropic-messages")}})});
        ops.emplace_back(DocOp{"x.compaction", 1,
                               objectOf({{"autoCompactThreshold", Json(10000)},
                                         {"microcompactThreshold", Json(100)}})});
        EntryOp pad;
        pad.kind = "user";
        pad.body = userBody(std::string(1200, 'p'));
        ops.emplace_back(pad);
        const std::vector<std::tuple<std::string, std::string, bool>> specs = {
            {"c0", "E", true},  {"c1", "I", false}, {"c2", "P", false}, {"c3", "R", false},
            {"c4", "S", false}, {"c5", "T", false}, {"c6", "U", false}, {"c7", "V", false},
        };
        for (const auto &[callId, letter, isError] : specs) {
            EntryOp assistant;
            assistant.kind = "assistant";
            assistant.body = toolUseAssistantBody(callId);
            ops.emplace_back(assistant);
            EntryOp result;
            result.kind = "tool_result";
            Json content;
            if (callId == "c1") {
                content = arrayOf({objectOf({{"type", Json("image")},
                                             {"data", Json("AAAA")},
                                             {"mimeType", Json("image/png")}})});
            } else if (callId == "c2" || callId == "c0") {
                content = Json(std::string(4000, letter[0]));
            } else {
                content = Json(std::string(200, letter[0]));
            }
            result.body = objectOf({{"toolUseId", Json(callId)},
                                    {"name", Json("Read")},
                                    {"content", content},
                                    {"isError", Json(isError)}});
            ops.emplace_back(result);
        }
        auto committed = session->commit(std::move(ops));
        check(committed.has_value(), "compaction.micro_fixture_commit");
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            for (const auto &id : ro->state().entryOrder) {
                const auto it = ro->state().entries.find(id);
                if (it == ro->state().entries.end() || it->second.kind != "tool_result") continue;
                const Json *useId = it->second.body.find("toolUseId");
                if (useId == nullptr || !useId->isString()) continue;
                if (useId->asString() == "c0") fixture.c0EntryId = id;
                if (useId->asString() == "c1") fixture.c1EntryId = id;
                if (useId->asString() == "c2") fixture.c2EntryId = id;
            }
        }
    }
    auto host = makeHost(root);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "compaction.micro_open_view");
    auto input = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("micro")}, {"mode", Json("prompt")}})});
    check(input.has_value(), "compaction.micro_send_input");
    check(pollLive(*host, liveIdle, thinking::test::scaledTimeout(8000)),
          "compaction.micro_finishes_idle");
    check(server.summaryHits("/v1/micro") == 0, "compaction.micro_no_compaction_task");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        check(countTasks(state, "compact") == 0, "compaction.micro_no_compact_task");
        const auto edits = entriesByKind(state, "context_edit");
        check(edits.size() == 1, "compaction.micro_single_context_edit");
        if (!edits.empty()) {
            check(
                edits[0].find("target")->asString() == fixture.c2EntryId &&
                    edits[0].find("replacement")->asString() == "[Old tool result content cleared]",
                "compaction.micro_target_old_plain_result");
        }
        auto projection = thinking::kernel::activeTranscript(state);
        const std::string replacement =
            projection && !projection->appliedEdits.empty()
                ? projection->appliedEdits[0].replacementText.value_or("")
                : "";
        check(projection.has_value() && projection->appliedEdits.size() == 1 &&
                  projection->appliedEdits[0].target == fixture.c2EntryId &&
                  replacement == "[Old tool result content cleared]",
              "compaction.micro_projection_applies_edit");
        check(!fixture.c0EntryId.empty() && !fixture.c1EntryId.empty() &&
                  fixture.c2EntryId != fixture.c0EntryId && fixture.c2EntryId != fixture.c1EntryId,
              "compaction.micro_protected_not_targeted");
        check(lastAssistantText(state) == "answer micro", "compaction.micro_main_runs");
    }
    check(host->shutdown().has_value(), "compaction.micro_shutdown");
    std::filesystem::remove_all(base);
}

static void testManualCompact(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-compaction-manual";
    std::filesystem::remove_all(base);
    const std::string work = base.string();
    std::filesystem::create_directories(work);
    const std::string root = work + "/sessions";
    const std::string sessionId = createIdleSession(root, work);
    if (sessionId.empty()) return;
    SessionStore store(root);
    {
        auto session = store.openWritable(sessionId);
        if (!session) return;
        EntryOp entry;
        entry.kind = "user";
        entry.body = userBody("manual transcript");
        auto committed =
            session->commit({Op{DocOp{"x.generation.llm", 1,
                                      objectOf({{"url", Json(server.url("/v1/manual"))},
                                                {"wire", Json("anthropic-messages")}})}},
                             Op{entry}});
        check(committed.has_value(), "compaction.manual_fixture_commit");
    }
    auto host = makeHost(root);
    if (!host) return;
    auto compact =
        host->submit(CommandEnvelope{2, "compact", objectOf({{"session", Json(sessionId)}})});
    check(compact.has_value() && compact->find("taskId")->isString(), "compaction.manual_command");
    const std::string taskId = compact ? compact->find("taskId")->asString() : "";
    bool done = false;
    const auto deadline = std::chrono::steady_clock::now() + thinking::test::scaledTimeout(5000);
    while (std::chrono::steady_clock::now() < deadline) {
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto it = ro->state().tasks.find(taskId);
            if (it != ro->state().tasks.end() && it->second.status == "done") {
                done = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(done, "compaction.manual_task_done");
    check(server.summaryHits("/v1/manual") == 1, "compaction.manual_one_summary_request");
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto compactions = entriesByKind(ro->state(), "compaction");
        check(compactions.size() == 1 &&
                  compactions[0].find("summary")->asString() == "MANUAL SUMMARY",
              "compaction.manual_entry_written");
    }
    check(host->shutdown().has_value(), "compaction.manual_shutdown");
    std::filesystem::remove_all(base);
}

int main() {
    MockSseServer server;
    testAutoCompactionSuccess(server);
    testFailureFuseAndNextRunReset(server);
    testRapidRefillFuse(server);
    testMicrocompact(server);
    testManualCompact(server);
    return g_fail == 0 ? 0 : 1;
}
