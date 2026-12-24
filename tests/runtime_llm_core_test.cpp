#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/json.h"
#include "runtime/effect/net_provider.h"
#include "runtime/llm/anthropic.h"
#include "runtime/llm/sse_parser.h"
#include "runtime/llm/stream.h"
#include "support/timeout.h"

using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::runtime::EffectContext;
using thinking::runtime::llm::AnthropicStream;
using thinking::runtime::llm::LlmStream;
using thinking::runtime::llm::LlmStreamProvider;
using thinking::runtime::llm::LlmStreamRequest;
using thinking::runtime::llm::LlmStreamResult;
using thinking::runtime::llm::SseEvent;
using thinking::runtime::llm::SseParser;
using thinking::runtime::llm::StreamEvent;
using thinking::runtime::llm::StreamEventKind;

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
        check(listenFd >= 0, "llm.server.socket");
        check(::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0,
              "llm.server.setsockopt");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
              "llm.server.bind");
        check(::listen(listenFd, 16) == 0, "llm.server.listen");
        socklen_t len = sizeof(addr);
        check(::getsockname(listenFd, reinterpret_cast<sockaddr *>(&addr), &len) == 0,
              "llm.server.getsockname");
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
        return hitsMap.contains(path) ? hitsMap[path] : 0;
    }

private:
    static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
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
    void sendAll(int fd, const std::string &data) {
        std::size_t sent = 0;
        while (sent < data.size()) {
            const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
            if (n <= 0) return;
            sent += static_cast<std::size_t>(n);
        }
    }
    void sendHeaders(int fd, int status, const std::string &extra) {
        sendAll(fd, "HTTP/1.1 " + std::to_string(status) + " OK\r\n" + extra +
                        "Connection: close\r\n\r\n");
    }
    void handleConnection(int fd) {
        std::string buffer;
        char chunk[4096];
        while (!buffer.contains("\r\n\r\n")) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) return;
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        const std::size_t sp1 = buffer.find(' ');
        const std::size_t sp2 =
            sp1 == std::string::npos ? std::string::npos : buffer.find(' ', sp1 + 1);
        const std::string path = sp1 == std::string::npos || sp2 == std::string::npos
                                     ? "/"
                                     : buffer.substr(sp1 + 1, sp2 - sp1 - 1);
        {
            std::scoped_lock lock(hitsMutex);
            hitsMap[path] += 1;
        }
        if (path == "/anthropic") {
            sendHeaders(fd, 200, "Content-Type: text/event-stream\r\n");
            const std::string stream =
                sseEvent(
                    "message_start",
                    R"({"type":"message_start","message":{"id":"msg_1","model":"claude","usage":{"input_tokens":10,"cache_read_input_tokens":3,"cache_creation_input_tokens":4,"cache_creation":{"ephemeral_1h_input_tokens":2}}}})") +
                sseEvent(
                    "content_block_start",
                    R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})") +
                sseEvent(
                    "content_block_delta",
                    R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Think"}})") +
                sseEvent(
                    "content_block_delta",
                    R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"SIG"}})") +
                sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
                sseEvent(
                    "content_block_start",
                    R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})") +
                sseEvent(
                    "content_block_delta",
                    R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"Hello "}})") +
                sseEvent(
                    "content_block_delta",
                    R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"world"}})") +
                sseEvent(
                    "content_block_delta",
                    R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":""}})") +
                sseEvent("content_block_stop", R"({"type":"content_block_stop","index":1})") +
                sseEvent(
                    "content_block_start",
                    R"({"type":"content_block_start","index":2,"content_block":{"type":"tool_use","id":"toolu_1","name":"Read","input":{}}})") +
                sseEvent(
                    "content_block_delta",
                    R"({"type":"content_block_delta","index":2,"delta":{"type":"input_json_delta","partial_json":"{\"path\":"}})") +
                sseEvent(
                    "content_block_delta",
                    R"({"type":"content_block_delta","index":2,"delta":{"type":"input_json_delta","partial_json":"\"/a\"}"}})") +
                sseEvent("content_block_stop", R"({"type":"content_block_stop","index":2})") +
                sseEvent(
                    "message_delta",
                    R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":7}})") +
                sseEvent("message_stop", R"({"type":"message_stop"})");
            for (std::size_t pos = 0; pos < stream.size(); pos += 37) {
                sendAll(fd, stream.substr(pos, 37));
                sleepMs(1);
            }
        } else if (path == "/empty") {
            sendHeaders(fd, 200, "Content-Type: text/event-stream\r\n");
            sendAll(
                fd,
                sseEvent("message_start",
                         R"({"type":"message_start","message":{"usage":{"input_tokens":1}}})") +
                    sseEvent(
                        "content_block_start",
                        R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})") +
                    sseEvent(
                        "content_block_delta",
                        R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":""}})") +
                    sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
                    sseEvent(
                        "message_delta",
                        R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":0}})") +
                    sseEvent("message_stop", R"({"type":"message_stop"})"));
        } else if (path == "/error-sse") {
            sendHeaders(fd, 200, "Content-Type: text/event-stream\r\n");
            sendAll(
                fd,
                sseEvent(
                    "error",
                    R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})"));
        } else if (path == "/redirect") {
            sendAll(fd,
                    "HTTP/1.1 302 Found\r\nLocation: /anthropic\r\nContent-Length: "
                    "13\r\n\r\nredirect-body");
        } else if (path == "/status500") {
            const std::string body = R"({"error":{"message":"server down"}})";
            sendAll(fd,
                    "HTTP/1.1 500 Internal Server Error\r\nContent-Type: "
                    "application/json\r\nContent-Length: " +
                        std::to_string(body.size()) + "\r\n\r\n" + body);
        } else if (path == "/slow-stream") {
            sendHeaders(fd, 200, "Content-Type: text/event-stream\r\n");
            sendAll(
                fd,
                sseEvent("message_start",
                         R"({"type":"message_start","message":{"usage":{"input_tokens":1}}})") +
                    sseEvent(
                        "content_block_start",
                        R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"));
            const char letters[] = {'a', 'b', 'c', 'd', 'e'};
            for (const char letter : letters) {
                if (stop.load()) return;
                sendAll(
                    fd,
                    sseEvent(
                        "content_block_delta",
                        std::string(
                            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":")") +
                            letter + R"("}})"));
                sleepMs(35);
            }
            sendAll(
                fd,
                sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
                    sseEvent(
                        "message_delta",
                        R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":5}})") +
                    sseEvent("message_stop", R"({"type":"message_stop"})"));
        } else if (path == "/cancel") {
            sendHeaders(fd, 200, "Content-Type: text/event-stream\r\n");
            sendAll(
                fd,
                sseEvent("message_start",
                         R"({"type":"message_start","message":{"usage":{"input_tokens":1}}})") +
                    sseEvent(
                        "content_block_start",
                        R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})") +
                    sseEvent(
                        "content_block_delta",
                        R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"A"}})"));
            const auto deadline =
                std::chrono::steady_clock::now() + thinking::test::scaledTimeout(1000);
            while (!stop.load() && std::chrono::steady_clock::now() < deadline) sleepMs(10);
        } else {
            sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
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
};

static void testSseParser() {
    SseParser parser;
    std::vector<SseEvent> events;
    parser.feed(
        ": comment\n\nevent: alpha\ndata: line1\ndata: line2\n\n"
        "data: default\r\n\r\ndata: tail",
        &events);
    check(events.size() == 2 && events[0].event == "alpha" && events[0].data == "line1\nline2" &&
              events[1].event == "message" && events[1].data == "default",
          "llm.sse.basic_multiline_default_crlf_comment");
    parser.finish(&events);
    check(events.size() == 3 && events[2].data == "tail", "llm.sse.eof_flush");
    parser.reset();
    events.clear();
    const std::string longLine = "data: " + std::string(100000, 'x') + "\n\n";
    for (std::size_t i = 0; i < longLine.size(); i += 17)
        parser.feed(longLine.substr(i, 17), &events);
    check(events.size() == 1 && events[0].data.size() == 100000, "llm.sse.long_line_100k");
    events.clear();
    parser.feed("event: split\ndata: payload\r\n", &events);
    check(events.empty(), "llm.sse.incomplete_not_dispatched");
    parser.finish(&events);
    check(events.size() == 1 && events[0].event == "split" && events[0].data == "payload",
          "llm.sse.eof_flush_event");
    events.clear();
    parser.feed("data:\n\n", &events);
    check(events.size() == 1 && events[0].data.empty(), "llm.sse.empty_data_dispatched");
}

static void testAnthropicDirect() {
    SseParser parser;
    AnthropicStream stream;
    std::vector<SseEvent> events;
    parser.feed(
        sseEvent("message_start",
                 R"({"type":"message_start","message":{"usage":{"input_tokens":2}}})") +
            sseEvent(
                "content_block_start",
                R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})") +
            sseEvent(
                "content_block_delta",
                R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":""}})") +
            sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
            sseEvent(
                "message_delta",
                R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":1}})") +
            sseEvent("message_stop", R"({"type":"message_stop"})"),
        &events);
    std::vector<StreamEvent> all;
    for (const auto &ev : events) {
        auto produced = stream.consume(ev);
        all.insert(all.end(), produced.begin(), produced.end());
    }
    auto result = stream.finish();
    check(result.ok && !result.streamedOutput && result.stopReason == "end_turn" &&
              result.blocks.size() == 1 && result.blocks[0].find("text")->asString().empty(),
          "llm.anthropic.empty_delta_not_streamed");
    bool hasTextDelta = false;
    for (const auto &ev : all) hasTextDelta = hasTextDelta || ev.kind == StreamEventKind::TextDelta;
    check(!hasTextDelta, "llm.anthropic.empty_delta_no_event");

    SseParser parser2;
    AnthropicStream stream2;
    std::vector<SseEvent> events2;
    parser2.feed(
        sseEvent(
            "content_block_start",
            R"({"type":"content_block_start","index":0,"content_block":{"type":"redacted_thinking","data":"ENC"}})") +
            sseEvent(
                "content_block_start",
                R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})") +
            sseEvent(
                "content_block_delta",
                R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"x"}})") +
            sseEvent("message_stop", R"({"type":"message_stop"})"),
        &events2);
    for (const auto &ev : events2) (void)stream2.consume(ev);
    auto result2 = stream2.finish();
    check(result2.ok && result2.streamedOutput && result2.blocks.size() == 2 &&
              result2.blocks[0].find("type")->asString() == "redacted_thinking" &&
              result2.blocks[0].find("data")->asString() == "ENC" &&
              result2.blocks[1].find("type")->asString() == "text",
          "llm.anthropic.redacted_thinking_and_text");
}

static void testProviderStreaming(MockSseServer &server) {
    std::vector<std::pair<std::string, std::string>> live;
    LlmStream stream([&live](std::string_view target, std::string_view append) {
        live.emplace_back(std::string(target), std::string(append));
    });
    LlmStreamRequest request;
    request.url = server.url("/anthropic");
    request.body = R"({"model":"claude"})";
    auto result = stream.stream(request);
    check(result.has_value(), "llm.stream.eval_anthropic");
    if (!result) return;
    check(result->ok && result->stopReason == "tool_use", "llm.anthropic.result_ok_stop");
    check(result->streamedOutput, "llm.anthropic.streamed_output_true");
    check(result->usage.input == 10 && result->usage.output == 7 && result->usage.cacheRead == 3 &&
              result->usage.cacheWrite == 4 && result->usage.cacheWrite1h == 2,
          "llm.anthropic.usage_fields");
    check(result->blocks.size() == 3, "llm.anthropic.blocks_count");
    if (result->blocks.size() == 3) {
        const auto &thinking = result->blocks[0];
        const auto &text = result->blocks[1];
        const auto &tool = result->blocks[2];
        check(thinking.find("type")->asString() == "thinking" &&
                  thinking.find("thinking")->asString() == "Think" &&
                  thinking.find("signature")->asString() == "SIG",
              "llm.anthropic.thinking_signature");
        check(text.find("type")->asString() == "text" &&
                  text.find("text")->asString() == "Hello world",
              "llm.anthropic.text_block");
        check(tool.find("type")->asString() == "tool_use" &&
                  tool.find("id")->asString() == "toolu_1" &&
                  tool.find("name")->asString() == "Read" &&
                  tool.find("input")->find("path")->asString() == "/a",
              "llm.anthropic.tool_use_input_accumulated");
    }
    bool sawThinkingStart = false, sawThinkingDelta = false, sawThinkingEnd = false;
    bool sawToolStart = false, sawToolDelta = false, sawDone = false, sawUsage = false;
    for (const auto &event : result->events) {
        if (event.kind == StreamEventKind::ThinkingStart) sawThinkingStart = true;
        if (event.kind == StreamEventKind::ThinkingDelta) sawThinkingDelta = true;
        if (event.kind == StreamEventKind::ThinkingEnd && event.signature == "SIG")
            sawThinkingEnd = true;
        if (event.kind == StreamEventKind::ToolCallStart && event.callId == "toolu_1")
            sawToolStart = true;
        if (event.kind == StreamEventKind::ToolCallDelta) sawToolDelta = true;
        if (event.kind == StreamEventKind::Done) sawDone = true;
        if (event.kind == StreamEventKind::Usage) sawUsage = true;
    }
    check(sawThinkingStart && sawThinkingDelta && sawThinkingEnd && sawToolStart && sawToolDelta &&
              sawDone && sawUsage,
          "llm.anthropic.stream_events");
    bool sawTextPatch = false, sawThinkingPatch = false;
    for (const auto &[target, append] : live) {
        if (target == "partial:stream.1.text" && append == "Hello ") sawTextPatch = true;
        if (target == "partial:stream.0.thinking" && append == "Think") sawThinkingPatch = true;
    }
    check(sawTextPatch && sawThinkingPatch, "llm.anthropic.live_patches");

    LlmStreamProvider provider;
    auto json = provider.perform("llm.stream",
                                 objectOf({{"url", Json(server.url("/anthropic"))},
                                           {"body", Json(R"({"model":"claude"})")}}),
                                 EffectContext{});
    check(json.has_value() && json->find("ok")->asBool() &&
              json->find("blocks")->asArray().size() == 3 &&
              json->find("usage")->find("cacheWrite1h")->asInt() == 2 &&
              json->find("stopReason")->asString() == "tool_use",
          "llm.provider.result_summary_json");

    auto empty = stream.stream(LlmStreamRequest{server.url("/empty"), {}, "", "", ""});
    check(empty.has_value() && empty->ok && !empty->streamedOutput && empty->blocks.size() == 1 &&
              empty->blocks[0].find("text")->asString().empty(),
          "llm.anthropic.empty_response_streamed_false");
}

static void testErrorsAndTransport(MockSseServer &server) {
    LlmStreamProvider provider;
    EffectContext ctx;
    auto errorSse = provider.perform(
        "llm.stream", objectOf({{"url", Json(server.url("/error-sse"))}, {"body", Json("{}")}}),
        ctx);
    check(errorSse.has_value() && !errorSse->find("ok")->asBool() &&
              errorSse->find("error")->asString() == "Overloaded" &&
              errorSse->find("errorClass")->asString() == "overloaded_error",
          "llm.anthropic.sse_error_event");

    const int anthropicHitsBefore = server.hits("/anthropic");
    auto redirect = provider.perform(
        "llm.stream", objectOf({{"url", Json(server.url("/redirect"))}, {"body", Json("{}")}}),
        ctx);
    check(redirect.has_value() && !redirect->find("ok")->asBool() &&
              redirect->find("status")->asInt() == 302 &&
              redirect->find("errorClass")->asString() == "http" &&
              redirect->find("errorBody")->asString() == "redirect-body" &&
              server.hits("/anthropic") == anthropicHitsBefore,
          "llm.transport.no_redirect");

    auto status500 = provider.perform(
        "llm.stream", objectOf({{"url", Json(server.url("/status500"))}, {"body", Json("{}")}}),
        ctx);
    check(status500.has_value() && !status500->find("ok")->asBool() &&
              status500->find("status")->asInt() == 500 &&
              status500->find("errorBody")->asString().contains("server down"),
          "llm.transport.http_error_body");

    std::atomic<bool> cancelFlag{false};
    std::thread canceller([&cancelFlag] {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        cancelFlag.store(true);
    });
    EffectContext cancelCtx = ctx;
    cancelCtx.cancelled = [&cancelFlag] { return cancelFlag.load(); };
    const auto started = std::chrono::steady_clock::now();
    auto cancelled = provider.perform(
        "llm.stream", objectOf({{"url", Json(server.url("/cancel"))}, {"body", Json("{}")}}),
        cancelCtx);
    canceller.join();
    const auto cancelElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - started)
                                   .count();
    check(cancelled.has_value() && !cancelled->find("ok")->asBool() &&
              cancelled->find("errorClass")->asString() == "aborted" && cancelElapsed < 700,
          "llm.transport.cancel_aborts");

    std::atomic<bool> pauseFlag{true};
    std::thread unpauser([&pauseFlag] {
        std::this_thread::sleep_for(std::chrono::milliseconds(140));
        pauseFlag.store(false);
    });
    LlmStream stream;
    auto paused = stream.stream(LlmStreamRequest{server.url("/slow-stream"), {}, "{}", "", ""}, {},
                                [&pauseFlag] { return pauseFlag.load(); });
    unpauser.join();
    check(paused.has_value() && paused->ok && paused->blocks.size() == 1 &&
              paused->blocks[0].find("text")->asString() == "abcde",
          "llm.transport.pause_backpressure_no_loss");

    LlmStreamProvider shutdownProvider;
    auto beforeShutdown = shutdownProvider.perform(
        "llm.stream", objectOf({{"url", Json(server.url("/empty"))}, {"body", Json("{}")}}), ctx);
    check(beforeShutdown.has_value() && beforeShutdown->find("ok")->asBool(),
          "llm.provider.before_shutdown");
    shutdownProvider.shutdown();
    auto afterShutdown = shutdownProvider.perform(
        "llm.stream", objectOf({{"url", Json(server.url("/empty"))}, {"body", Json("{}")}}), ctx);
    check(afterShutdown.has_value() && !afterShutdown->find("ok")->asBool() &&
              afterShutdown->find("errorClass")->asString() == "shutting_down",
          "llm.transport.shutdown_gate");

    auto invalidArgs = provider.perform("llm.stream", Json::object(), ctx);
    check(!invalidArgs.has_value() && invalidArgs.error().code == "llm_error",
          "llm.provider.missing_url");
    auto unknown = provider.perform("llm.unknown", Json::object(), ctx);
    check(!unknown.has_value() && unknown.error().code == "unsupported_effect",
          "llm.provider.unknown_kind");
}

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    testSseParser();
    testAnthropicDirect();
    MockSseServer server;
    testProviderStreaming(server);
    testErrorsAndTransport(server);
    return g_fail == 0 ? 0 : 1;
}
