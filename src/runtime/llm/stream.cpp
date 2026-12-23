#include "runtime/llm/stream.h"

#include <iterator>
#include <utility>
#include <variant>

#include "runtime/llm/anthropic.h"
#include "runtime/llm/openai.h"
#include "runtime/llm/sse_parser.h"

namespace thinking::runtime::llm {

namespace {

void appendLivePatch(const StreamEvent &event, const LlmLiveFn &live) {
    if (!live) return;
    const int index = event.blockIndex < 0 ? 0 : static_cast<int>(event.blockIndex);
    if (event.kind == StreamEventKind::TextDelta && !event.text.empty()) {
        live("partial:stream." + std::to_string(index) + ".text", event.text);
    } else if (event.kind == StreamEventKind::ThinkingDelta && !event.text.empty()) {
        live("partial:stream." + std::to_string(index) + ".thinking", event.text);
    }
}

kernel::Json usageToJson(const StreamUsage &usage) {
    kernel::Json::Object obj{{"input", kernel::Json(usage.input)},
                             {"output", kernel::Json(usage.output)},
                             {"cacheRead", kernel::Json(usage.cacheRead)},
                             {"cacheWrite", kernel::Json(usage.cacheWrite)}};
    if (usage.cacheWrite1h > 0) obj.emplace("cacheWrite1h", kernel::Json(usage.cacheWrite1h));
    if (usage.costMicros) obj.emplace("costMicros", kernel::Json(*usage.costMicros));
    return kernel::Json(std::move(obj));
}

}  // namespace

LlmStream::LlmStream(LlmLiveFn live) : m_live(std::move(live)) {}

void LlmStream::shutdown() { m_transport.shutdown(); }
bool LlmStream::isShutdown() const { return m_transport.isShutdown(); }

std::expected<LlmStreamResult, kernel::Error> LlmStream::stream(
    const LlmStreamRequest &request, const std::function<bool()> &cancelled,
    const std::function<bool()> &paused) {
    SseParser parser;
    using ParserVariant =
        std::variant<AnthropicStream, OpenAiCompletionsStream, OpenAiResponsesStream>;
    ParserVariant parserImpl = AnthropicStream{};
    if (request.wire == "anthropic-messages") {
        parserImpl = AnthropicStream{};
    } else if (request.wire == "openai-completions") {
        parserImpl = OpenAiCompletionsStream{};
    } else if (request.wire == "openai-responses") {
        parserImpl = OpenAiResponsesStream{};
    } else {
        LlmStreamResult failed;
        failed.ok = false;
        failed.error = "unsupported wire: " + request.wire;
        failed.errorClass = "fatal";
        return failed;
    }
    const auto parserStreamed = [&parserImpl]() {
        return std::visit([](const auto &p) { return p.streamedOutput(); }, parserImpl);
    };
    const auto parserFinish = [&parserImpl]() {
        return std::visit([](const auto &p) { return p.finish(); }, parserImpl);
    };
    LlmStreamResult result;
    std::string rawBody;
    TransportRequest transportRequest;
    transportRequest.url = request.url;
    transportRequest.headers = request.headers;
    transportRequest.body = request.body;
    transportRequest.timeoutMs = request.timeoutMs;

    std::vector<StreamEvent> collected;
    auto consumeSse = [&](const std::vector<SseEvent> &sseEvents) {
        for (const auto &sse : sseEvents) {
            std::vector<StreamEvent> events;
            std::visit(
                [&](auto &p) {
                    auto produced = p.consume(sse);
                    events.insert(events.end(), std::make_move_iterator(produced.begin()),
                                  std::make_move_iterator(produced.end()));
                },
                parserImpl);
            for (auto &event : events) {
                appendLivePatch(event, m_live);
                collected.push_back(std::move(event));
            }
        }
    };

    TransportCallbacks callbacks;
    callbacks.cancelled = cancelled;
    callbacks.paused = paused;
    callbacks.onData = [&](std::string_view chunk) {
        if (rawBody.size() < (1U << 20U)) rawBody.append(chunk);
        std::vector<SseEvent> sseEvents;
        parser.feed(chunk, &sseEvents);
        consumeSse(sseEvents);
    };

    auto transportResult = m_transport.fetch(transportRequest, callbacks);
    if (!transportResult) {
        LlmStreamResult failed;
        failed.ok = false;
        failed.error = transportResult.error().message;
        failed.errorClass = transportResult.error().code;
        failed.streamedOutput = parserStreamed();
        failed.events = std::move(collected);
        return failed;
    }
    std::vector<SseEvent> trailing;
    parser.finish(&trailing);
    consumeSse(trailing);
    if (transportResult->status < 200 || transportResult->status >= 300) {
        LlmStreamResult failed;
        failed.ok = false;
        failed.error = "HTTP " + std::to_string(transportResult->status);
        failed.errorClass = "http";
        failed.status = transportResult->status;
        failed.errorBody = rawBody;
        failed.events = std::move(collected);
        failed.streamedOutput = parserStreamed();
        return failed;
    }
    LlmStreamResult finished = parserFinish();
    finished.events = std::move(collected);
    finished.status = transportResult->status;
    return finished;
}

LlmStreamProvider::LlmStreamProvider(LlmLiveFn live) : m_stream(std::move(live)) {}

void LlmStreamProvider::shutdown() { m_stream.shutdown(); }

std::expected<kernel::Json, kernel::Error> LlmStreamProvider::perform(
    const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const {
    if (kind != "llm.stream") {
        return std::unexpected(kernel::Error{"unsupported_effect", "unknown llm kind " + kind});
    }
    const kernel::Json *url = args.find("url");
    if (!url || !url->isString() || url->asString().empty()) {
        return std::unexpected(kernel::Error{"llm_error", "url required"});
    }
    LlmStreamRequest request;
    request.url = url->asString();
    if (const kernel::Json *body = args.find("body"); body && body->isString()) {
        request.body = body->asString();
    }
    if (const kernel::Json *headers = args.find("headers"); headers && headers->isArray()) {
        for (const auto &item : headers->asArray()) {
            if (item.isString()) request.headers.push_back(item.asString());
        }
    }
    if (const kernel::Json *model = args.find("model"); model && model->isString()) {
        request.model = model->asString();
    }
    if (const kernel::Json *provider = args.find("provider"); provider && provider->isString()) {
        request.provider = provider->asString();
    }
    if (const kernel::Json *wire = args.find("wire"); wire && wire->isString()) {
        request.wire = wire->asString();
    }
    if (const kernel::Json *timeout = args.find("timeoutMs");
        timeout && timeout->isInt() && timeout->asInt() > 0) {
        request.timeoutMs = timeout->asInt();
    }
    std::scoped_lock lock(m_mutex);
    auto streamed = m_stream.stream(request, ctx.cancelled, ctx.paused);
    if (!streamed) {
        return kernel::objectOf({{"ok", kernel::Json(false)},
                                 {"error", kernel::Json(streamed.error().message)},
                                 {"errorClass", kernel::Json(streamed.error().code)}});
    }
    const LlmStreamResult &result = *streamed;
    if (!result.ok) {
        kernel::Json::Object obj{{"ok", kernel::Json(false)},
                                 {"error", kernel::Json(result.error)},
                                 {"streamedOutput", kernel::Json(result.streamedOutput)}};
        if (!result.errorClass.empty()) obj.emplace("errorClass", kernel::Json(result.errorClass));
        if (result.status) obj.emplace("status", kernel::Json(*result.status));
        if (!result.errorBody.empty()) obj.emplace("errorBody", kernel::Json(result.errorBody));
        return kernel::Json(std::move(obj));
    }
    kernel::Json::Array blocks;
    for (const auto &block : result.blocks) blocks.push_back(block);
    kernel::Json::Object obj{{"ok", kernel::Json(true)},
                             {"stopReason", kernel::Json(result.stopReason)},
                             {"blocks", kernel::Json(std::move(blocks))},
                             {"usage", usageToJson(result.usage)},
                             {"streamedOutput", kernel::Json(result.streamedOutput)}};
    if (result.providerState) obj.emplace("providerState", *result.providerState);
    return kernel::Json(std::move(obj));
}

}  // namespace thinking::runtime::llm
