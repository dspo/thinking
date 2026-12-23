#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/json.h"
#include "runtime/llm/error_map.h"
#include "runtime/llm/openai.h"
#include "runtime/llm/sse_parser.h"
#include "runtime/llm/stream.h"

using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::runtime::EffectContext;
using thinking::runtime::llm::classifyError;
using thinking::runtime::llm::ErrorClass;
using thinking::runtime::llm::errorClassName;
using thinking::runtime::llm::extractErrorCode;
using thinking::runtime::llm::LlmStream;
using thinking::runtime::llm::LlmStreamProvider;
using thinking::runtime::llm::LlmStreamRequest;
using thinking::runtime::llm::LlmStreamResult;
using thinking::runtime::llm::marksStreamedOutput;
using thinking::runtime::llm::OpenAiCompletionsStream;
using thinking::runtime::llm::OpenAiResponsesStream;
using thinking::runtime::llm::shouldRetry;
using thinking::runtime::llm::SseEvent;
using thinking::runtime::llm::SseParser;
using thinking::runtime::llm::StreamEvent;
using thinking::runtime::llm::StreamEventKind;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string sse(const std::string &event, const std::string &data) {
    return "event: " + event + "\ndata: " + data + "\n\n";
}

static std::string chatData(const std::string &data) { return "data: " + data + "\n\n"; }

template <typename Parser>
static LlmStreamResult parseAll(Parser &parser, const std::string &text,
                                std::vector<StreamEvent> *eventsOut = nullptr) {
    SseParser sseParser;
    std::vector<SseEvent> events;
    sseParser.feed(text, &events);
    sseParser.finish(&events);
    std::vector<StreamEvent> producedAll;
    for (const auto &ev : events) {
        auto produced = parser.consume(ev);
        producedAll.insert(producedAll.end(), produced.begin(), produced.end());
    }
    if (eventsOut != nullptr) *eventsOut = producedAll;
    return parser.finish();
}

static void testCompletionsWire() {
    OpenAiCompletionsStream parser;
    const std::string stream =
        chatData(
            R"({"id":"c1","choices":[{"index":0,"delta":{"role":"assistant","reasoning_content":"reason-"},"finish_reason":null}]})") +
        chatData(
            R"({"id":"c1","choices":[{"index":0,"delta":{"reasoning_content":"more"},"finish_reason":null}]})") +
        chatData(
            R"({"id":"c1","choices":[{"index":0,"delta":{"content":"Hello "},"finish_reason":null}]})") +
        chatData(
            R"({"id":"c1","choices":[{"index":0,"delta":{"content":"world"},"finish_reason":null}]})") +
        chatData(
            R"({"id":"c1","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call_1","type":"function","function":{"name":"Read","arguments":"{\"path\":"}}]},"finish_reason":null}]})") +
        chatData(
            R"({"id":"c1","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"/x\"}"}}]},"finish_reason":null}]})") +
        chatData(
            R"({"id":"c1","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":10,"completion_tokens":5,"prompt_tokens_details":{"cached_tokens":3}}})") +
        chatData("[DONE]");
    std::vector<StreamEvent> events;
    auto result = parseAll(parser, stream, &events);
    check(result.ok && result.stopReason == "tool_use" && result.streamedOutput,
          "openai.chat.result_basic");
    check(result.usage.input == 10 && result.usage.output == 5 && result.usage.cacheRead == 3,
          "openai.chat.usage");
    check(result.blocks.size() == 3, "openai.chat.blocks_count");
    if (result.blocks.size() == 3) {
        check(result.blocks[0].find("type")->asString() == "thinking" &&
                  result.blocks[0].find("thinking")->asString() == "reason-more",
              "openai.chat.reasoning_block");
        check(result.blocks[1].find("type")->asString() == "text" &&
                  result.blocks[1].find("text")->asString() == "Hello world",
              "openai.chat.text_block");
        check(result.blocks[2].find("type")->asString() == "tool_use" &&
                  result.blocks[2].find("id")->asString() == "call_1" &&
                  result.blocks[2].find("name")->asString() == "Read" &&
                  result.blocks[2].find("input")->find("path")->asString() == "/x",
              "openai.chat.tool_call_block");
    }
    bool sawThinkingStart = false, sawToolStart = false, sawToolDelta = false, sawUsage = false,
         sawDone = false, sawText = false;
    for (const auto &ev : events) {
        if (ev.kind == StreamEventKind::ThinkingStart) sawThinkingStart = true;
        if (ev.kind == StreamEventKind::ToolCallStart && ev.callId == "call_1") sawToolStart = true;
        if (ev.kind == StreamEventKind::ToolCallDelta) sawToolDelta = true;
        if (ev.kind == StreamEventKind::Usage) sawUsage = true;
        if (ev.kind == StreamEventKind::Done) sawDone = true;
        if (ev.kind == StreamEventKind::TextDelta && ev.text == "Hello ") sawText = true;
    }
    check(sawThinkingStart && sawToolStart && sawToolDelta && sawUsage && sawDone && sawText,
          "openai.chat.events");

    OpenAiCompletionsStream refusalParser;
    const std::string refusalStream =
        chatData(
            R"({"choices":[{"index":0,"delta":{"refusal":"I cannot do that"},"finish_reason":"content_filter"}]})") +
        chatData("[DONE]");
    auto refusal = parseAll(refusalParser, refusalStream);
    check(refusal.ok && refusal.stopReason == "refusal" && refusal.blocks.size() == 1 &&
              refusal.blocks[0].find("text")->asString() == "I cannot do that" &&
              refusal.streamedOutput,
          "openai.chat.refusal_mapping");

    OpenAiCompletionsStream emptyParser;
    const std::string emptyStream =
        chatData(R"({"choices":[{"index":0,"delta":{"content":""},"finish_reason":"stop"}]})") +
        chatData("[DONE]");
    auto empty = parseAll(emptyParser, emptyStream);
    check(empty.ok && !empty.streamedOutput && empty.stopReason == "end_turn",
          "openai.chat.empty_delta_streamed_false");

    OpenAiCompletionsStream toolOnlyParser;
    const std::string toolOnlyStream =
        chatData(
            R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call_2","type":"function","function":{"name":"Ls","arguments":""}}]},"finish_reason":"tool_calls"}]})") +
        chatData("[DONE]");
    auto toolOnly = parseAll(toolOnlyParser, toolOnlyStream);
    check(toolOnly.ok && toolOnly.streamedOutput && toolOnly.blocks.size() == 1 &&
              toolOnly.blocks[0].find("input")->isObject(),
          "openai.chat.toolcall_start_sets_streamed");

    OpenAiCompletionsStream errorParser;
    const std::string errorStream =
        chatData(R"({"error":{"code":"insufficient_quota","message":"quota exceeded"}})");
    auto errorResult = parseAll(errorParser, errorStream);
    check(!errorResult.ok && errorResult.error == "quota exceeded" &&
              errorResult.errorClass == "insufficient_quota",
          "openai.chat.sse_error_mapping");
}

static void testResponsesWire() {
    OpenAiResponsesStream parser;
    const std::string stream =
        sse("response.created", R"({"type":"response.created","response":{"id":"resp_1"}})") +
        sse("response.output_item.added",
            R"({"type":"response.output_item.added","output_index":0,"item":{"id":"rs_1","type":"reasoning","summary":[]}})") +
        sse("response.reasoning_summary_text.delta",
            R"({"type":"response.reasoning_summary_text.delta","item_id":"rs_1","output_index":0,"delta":"Think"})") +
        sse("response.reasoning_summary_text.done",
            R"({"type":"response.reasoning_summary_text.done","item_id":"rs_1","output_index":0})") +
        sse("response.output_text.delta",
            R"({"type":"response.output_text.delta","output_index":1,"content_index":0,"delta":"Hello "})") +
        sse("response.output_text.delta",
            R"({"type":"response.output_text.delta","output_index":1,"content_index":0,"delta":"responses"})") +
        sse("response.output_item.added",
            R"({"type":"response.output_item.added","output_index":2,"item":{"id":"item_1","type":"function_call","call_id":"call_9","name":"Read","arguments":""}})") +
        sse("response.function_call_arguments.delta",
            R"({"type":"response.function_call_arguments.delta","item_id":"item_1","output_index":2,"delta":"{\"path\":"})") +
        sse("response.function_call_arguments.delta",
            R"({"type":"response.function_call_arguments.delta","item_id":"item_1","output_index":2,"delta":"\"/resp\"}"})") +
        sse("response.completed",
            R"({"type":"response.completed","response":{"id":"resp_1","status":"completed","usage":{"input_tokens":20,"output_tokens":8,"input_tokens_details":{"cached_tokens":4}},"output":[{"id":"rs_1","type":"reasoning","summary":[{"type":"summary_text","text":"Think"}]},{"id":"msg_1","type":"message","content":[{"type":"output_text","text":"Hello responses"}]},{"id":"item_1","type":"function_call","call_id":"call_9","name":"Read","arguments":"{\"path\":\"/resp\"}"}]}})");
    std::vector<StreamEvent> events;
    auto result = parseAll(parser, stream, &events);
    check(result.ok && result.stopReason == "tool_use" && result.streamedOutput,
          "openai.responses.result_basic");
    check(result.usage.input == 20 && result.usage.output == 8 && result.usage.cacheRead == 4,
          "openai.responses.usage");
    check(result.blocks.size() == 4, "openai.responses.blocks_count");
    if (result.blocks.size() == 4) {
        check(result.blocks[0].find("type")->asString() == "thinking" &&
                  result.blocks[0].find("thinking")->asString() == "Think",
              "openai.responses.reasoning_block");
        check(result.blocks[1].find("type")->asString() == "text" &&
                  result.blocks[1].find("text")->asString() == "Hello responses",
              "openai.responses.text_block");
        check(result.blocks[2].find("type")->asString() == "tool_use" &&
                  result.blocks[2].find("id")->asString() == "call_9" &&
                  result.blocks[2].find("name")->asString() == "Read" &&
                  result.blocks[2].find("input")->find("path")->asString() == "/resp",
              "openai.responses.function_call_block");
        const auto &state = result.blocks[3];
        check(state.find("type")->asString() == "provider_state" &&
                  state.find("provider")->asString() == "openai-responses" &&
                  state.find("items")->asArray().size() == 1 &&
                  state.find("items")->asArray()[0].find("id")->asString() == "rs_1",
              "openai.responses.provider_state_replay_block");
    }
    check(result.providerState.has_value() &&
              result.providerState->find("items")->asArray()[0].find("id")->asString() == "rs_1",
          "openai.responses.provider_state_field");
    bool sawThinking = false, sawToolStart = false, sawToolDelta = false, sawUsage = false,
         sawDone = false;
    for (const auto &ev : events) {
        if (ev.kind == StreamEventKind::ThinkingDelta && ev.text == "Think") sawThinking = true;
        if (ev.kind == StreamEventKind::ToolCallStart && ev.callId == "call_9") sawToolStart = true;
        if (ev.kind == StreamEventKind::ToolCallDelta) sawToolDelta = true;
        if (ev.kind == StreamEventKind::Usage) sawUsage = true;
        if (ev.kind == StreamEventKind::Done) sawDone = true;
    }
    check(sawThinking && sawToolStart && sawToolDelta && sawUsage && sawDone,
          "openai.responses.events");

    OpenAiResponsesStream refusalParser;
    const std::string refusalStream =
        sse("response.refusal.delta",
            R"({"type":"response.refusal.delta","delta":"Cannot comply"})") +
        sse("response.completed",
            R"({"type":"response.completed","response":{"status":"completed","incomplete_details":{"reason":"content_filter"},"usage":{"input_tokens":2,"output_tokens":1},"output":[]}})");
    auto refusal = parseAll(refusalParser, refusalStream);
    check(refusal.ok && refusal.stopReason == "refusal" && refusal.streamedOutput &&
              refusal.blocks.size() == 1 &&
              refusal.blocks[0].find("text")->asString() == "Cannot comply",
          "openai.responses.refusal_mapping");

    OpenAiResponsesStream errorParser;
    const std::string errorStream =
        sse("error", R"({"type":"error","code":"rate_limit_exceeded","message":"slow down"})");
    auto errorResult = parseAll(errorParser, errorStream);
    check(!errorResult.ok && errorResult.error == "slow down" &&
              errorResult.errorClass == "rate_limit_exceeded",
          "openai.responses.error_event");
}

static void testErrorClassification() {
    check(classifyError("rate limited", 429, "rate_limit_exceeded") == ErrorClass::Retryable,
          "error_map.rate_limit_retryable");
    check(classifyError("quota", 429, "insufficient_quota") == ErrorClass::Fatal,
          "error_map.business_code_overrides_429");
    const Json quotaBody = objectOf(
        {{"error", objectOf({{"code", Json("insufficient_quota")}, {"message", Json("no")}})}});
    check(classifyError("failed", 429, std::nullopt, &quotaBody) == ErrorClass::Fatal,
          "error_map.body_code_insufficient_quota");
    check(extractErrorCode(quotaBody) == "insufficient_quota", "error_map.extract_error_code");
    const Json typeBody = objectOf({{"error", objectOf({{"type", Json("overloaded_error")}})}});
    check(extractErrorCode(typeBody) == "overloaded_error" &&
              classifyError("x", 529, std::nullopt, &typeBody) == ErrorClass::Retryable,
          "error_map.anthropic_overloaded_retryable");
    check(classifyError("auth", 401, "authentication_error") == ErrorClass::Fatal,
          "error_map.anthropic_auth_fatal");
    check(classifyError("context", 400, "context_length_exceeded") == ErrorClass::Overflow,
          "error_map.context_length_overflow");
    check(
        classifyError("provider says maximum context length exceeded", 400) == ErrorClass::Overflow,
        "error_map.overflow_text_fallback");
    check(classifyError("prompt is too long: 300000 tokens", 400) == ErrorClass::Overflow,
          "error_map.prompt_too_long_overflow");
    check(classifyError("too many tokens", 500) == ErrorClass::Overflow,
          "error_map.overflow_priority_over_status");
    const Json zaiBody =
        objectOf({{"error", objectOf({{"code", Json("1308")}, {"message", Json("blocked")}})}});
    check(classifyError("blocked", 400, std::nullopt, &zaiBody) == ErrorClass::Fatal,
          "error_map.zai_1308_fatal");
    for (const int status : {408, 409, 425, 429, 500, 502, 503, 504}) {
        check(classifyError("unknown", status) == ErrorClass::Retryable,
              "error_map.retryable_status");
    }
    for (const int status : {400, 401, 403, 404}) {
        check(classifyError("unknown", status) == ErrorClass::Fatal, "error_map.fatal_status");
    }
    check(classifyError("plain unknown error") == ErrorClass::Fatal, "error_map.default_fatal");
    check(std::string(errorClassName(ErrorClass::Retryable)) == "retryable" &&
              std::string(errorClassName(ErrorClass::Overflow)) == "overflow" &&
              std::string(errorClassName(ErrorClass::Fatal)) == "fatal",
          "error_map.class_names");

    StreamEvent textDelta;
    textDelta.kind = StreamEventKind::TextDelta;
    textDelta.text = "x";
    StreamEvent emptyDelta;
    emptyDelta.kind = StreamEventKind::TextDelta;
    StreamEvent toolStart;
    toolStart.kind = StreamEventKind::ToolCallStart;
    StreamEvent toolDelta;
    toolDelta.kind = StreamEventKind::ToolCallDelta;
    toolDelta.argumentsDelta = "{}";
    StreamEvent emptyToolDelta;
    emptyToolDelta.kind = StreamEventKind::ToolCallDelta;
    check(marksStreamedOutput(textDelta) && !marksStreamedOutput(emptyDelta) &&
              marksStreamedOutput(toolStart) && marksStreamedOutput(toolDelta) &&
              !marksStreamedOutput(emptyToolDelta),
          "streamed_output.event_boundaries");
    check(shouldRetry(false, ErrorClass::Retryable) && !shouldRetry(true, ErrorClass::Retryable) &&
              shouldRetry(true, ErrorClass::Retryable, true) &&
              shouldRetry(true, ErrorClass::Overflow) && !shouldRetry(false, ErrorClass::Fatal),
          "streamed_output.retry_matrix");
}

class SingleSseServer {
public:
    SingleSseServer() : fd(::socket(AF_INET, SOCK_STREAM, 0)) {
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
              "openai.server.bind");
        ::listen(fd, 8);
        socklen_t len = sizeof(addr);
        ::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len);
        port = ntohs(addr.sin_port);
        thread = std::thread([this] { run(); });
    }
    ~SingleSseServer() {
        stop.store(true);
        if (fd >= 0) ::close(fd);
        if (thread.joinable()) thread.join();
    }
    std::string url(const std::string &path) const {
        return "http://127.0.0.1:" + std::to_string(port) + path;
    }

private:
    void run() {
        while (!stop.load()) {
            pollfd pfd{fd, POLLIN, 0};
            if (::poll(&pfd, 1, 20) <= 0) continue;
            const int client = ::accept(fd, nullptr, nullptr);
            if (client < 0) continue;
            char buf[4096];
            const ssize_t n = ::recv(client, buf, sizeof(buf), 0);
            if (n > 0) {
                const std::string req(buf, static_cast<std::size_t>(n));
                const bool responses = req.contains("/responses ");
                std::string body;
                if (responses) {
                    body =
                        sse("response.output_text.delta",
                            R"({"type":"response.output_text.delta","delta":"from responses"})") +
                        sse("response.completed",
                            R"({"type":"response.completed","response":{"status":"completed","usage":{"input_tokens":2,"output_tokens":1},"output":[]}})");
                } else {
                    body =
                        chatData(
                            R"({"choices":[{"index":0,"delta":{"content":"from chat"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1,"completion_tokens":2}})") +
                        chatData("[DONE]");
                }
                const std::string response =
                    "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: " +
                    std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                ::send(client, response.data(), response.size(), 0);
            }
            ::close(client);
        }
    }
    int fd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
};

static void testProviderWireSelection() {
    SingleSseServer server;
    LlmStreamProvider provider;
    EffectContext ctx;
    auto chat = provider.perform("llm.stream",
                                 objectOf({{"wire", Json("openai-completions")},
                                           {"url", Json(server.url("/chat"))},
                                           {"body", Json("{}")}}),
                                 ctx);
    check(chat.has_value() && chat->find("ok")->asBool() &&
              chat->find("blocks")->asArray()[0].find("text")->asString() == "from chat" &&
              chat->find("stopReason")->asString() == "end_turn",
          "openai.provider.completions_wire");
    auto responses = provider.perform("llm.stream",
                                      objectOf({{"wire", Json("openai-responses")},
                                                {"url", Json(server.url("/responses"))},
                                                {"body", Json("{}")}}),
                                      ctx);
    check(
        responses.has_value() && responses->find("ok")->asBool() &&
            responses->find("blocks")->asArray()[0].find("text")->asString() == "from responses" &&
            responses->find("usage")->find("input")->asInt() == 2,
        "openai.provider.responses_wire");
    auto badWire = provider.perform("llm.stream",
                                    objectOf({{"wire", Json("unknown-wire")},
                                              {"url", Json(server.url("/chat"))},
                                              {"body", Json("{}")}}),
                                    ctx);
    check(badWire.has_value() && !badWire->find("ok")->asBool() &&
              badWire->find("errorClass")->asString() == "fatal",
          "openai.provider.unknown_wire_rejected");
}

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    testCompletionsWire();
    testResponsesWire();
    testErrorClassification();
    testProviderWireSelection();
    return g_fail == 0 ? 0 : 1;
}
