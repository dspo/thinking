#include <string>
#include <utility>

#include "kernel/common/json.h"
#include "runtime/llm/openai.h"

namespace thinking::runtime::llm {

namespace {

std::int64_t intField(const kernel::Json &obj, std::string_view key, std::int64_t fallback = 0) {
    const kernel::Json *value = obj.find(key);
    return value && value->isInt() ? value->asInt() : fallback;
}

std::string stringField(const kernel::Json &obj, std::string_view key) {
    const kernel::Json *value = obj.find(key);
    return value && value->isString() ? value->asString() : "";
}

std::string normalizeStopReason(const std::string &reason) {
    if (reason == "stop") return "end_turn";
    if (reason == "length") return "max_tokens";
    if (reason == "tool_calls" || reason == "function_call") return "tool_use";
    if (reason == "content_filter") return "refusal";
    return reason;
}

void markError(OpenAiCompletionsStream *stream, std::string *error, std::string *errorClass,
               bool *errorSet, const kernel::Json &errorObj) {
    (void)stream;
    *errorSet = true;
    *error = stringField(errorObj, "message");
    if (error->empty()) *error = "provider stream error";
    *errorClass = stringField(errorObj, "code");
    if (errorClass->empty()) *errorClass = stringField(errorObj, "type");
}

}  // namespace

std::vector<StreamEvent> OpenAiCompletionsStream::consume(const SseEvent &event) {
    std::vector<StreamEvent> out;
    if (event.data == "[DONE]") {
        StreamEvent done;
        done.kind = StreamEventKind::Done;
        out.push_back(std::move(done));
        return out;
    }
    auto parsed = kernel::parseJson(event.data);
    if (!parsed || !parsed->isObject()) return out;
    const kernel::Json &data = *parsed;
    if (const kernel::Json *error = data.find("error"); error && error->isObject()) {
        markError(this, &m_error, &m_errorClass, &m_errorSet, *error);
        StreamEvent ev;
        ev.kind = StreamEventKind::Error;
        ev.data = *error;
        ev.text = m_error;
        out.push_back(std::move(ev));
        return out;
    }
    if (const kernel::Json *usage = data.find("usage"); usage && usage->isObject()) {
        m_usage.input = intField(*usage, "prompt_tokens", m_usage.input);
        m_usage.output = intField(*usage, "completion_tokens", m_usage.output);
        if (const kernel::Json *details = usage->find("prompt_tokens_details");
            details && details->isObject()) {
            m_usage.cacheRead = intField(*details, "cached_tokens", m_usage.cacheRead);
        }
        StreamEvent ev;
        ev.kind = StreamEventKind::Usage;
        ev.usage = m_usage;
        ev.data = *usage;
        out.push_back(std::move(ev));
    }
    const kernel::Json *choices = data.find("choices");
    if (!choices || !choices->isArray()) return out;
    for (const auto &choice : choices->asArray()) {
        if (!choice.isObject()) continue;
        if (const kernel::Json *finish = choice.find("finish_reason");
            finish && finish->isString() && !finish->asString().empty()) {
            m_stopReason = normalizeStopReason(finish->asString());
        }
        const kernel::Json *delta = choice.find("delta");
        if (!delta || !delta->isObject()) continue;
        if (const kernel::Json *reasoning = delta->find("reasoning_content");
            reasoning && reasoning->isString() && !reasoning->asString().empty()) {
            m_streamedOutput = true;
            if (!m_thinkingStarted) {
                m_thinkingStarted = true;
                StreamEvent start;
                start.kind = StreamEventKind::ThinkingStart;
                out.push_back(std::move(start));
            }
            m_reasoning += reasoning->asString();
            StreamEvent ev;
            ev.kind = StreamEventKind::ThinkingDelta;
            ev.text = reasoning->asString();
            out.push_back(std::move(ev));
        } else if (const kernel::Json *reasoningAlt = delta->find("reasoning");
                   reasoningAlt && reasoningAlt->isString() && !reasoningAlt->asString().empty()) {
            m_streamedOutput = true;
            if (!m_thinkingStarted) {
                m_thinkingStarted = true;
                StreamEvent start;
                start.kind = StreamEventKind::ThinkingStart;
                out.push_back(std::move(start));
            }
            m_reasoning += reasoningAlt->asString();
            StreamEvent ev;
            ev.kind = StreamEventKind::ThinkingDelta;
            ev.text = reasoningAlt->asString();
            out.push_back(std::move(ev));
        }
        if (const kernel::Json *content = delta->find("content");
            content && content->isString() && !content->asString().empty()) {
            m_streamedOutput = true;
            m_text += content->asString();
            StreamEvent ev;
            ev.kind = StreamEventKind::TextDelta;
            ev.text = content->asString();
            out.push_back(std::move(ev));
        }
        if (const kernel::Json *refusal = delta->find("refusal");
            refusal && refusal->isString() && !refusal->asString().empty()) {
            m_streamedOutput = true;
            m_refusal += refusal->asString();
            StreamEvent ev;
            ev.kind = StreamEventKind::TextDelta;
            ev.text = refusal->asString();
            ev.data = kernel::objectOf({{"refusal", kernel::Json(true)}});
            out.push_back(std::move(ev));
        }
        if (const kernel::Json *toolCalls = delta->find("tool_calls");
            toolCalls && toolCalls->isArray()) {
            for (const auto &call : toolCalls->asArray()) {
                if (!call.isObject()) continue;
                const int index = static_cast<int>(intField(call, "index", 0));
                const bool isNew = !m_tools.contains(index);
                auto &tool = m_tools[index];
                if (isNew) m_toolOrder.push_back(index);
                if (const std::string id = stringField(call, "id"); !id.empty()) tool.id = id;
                if (tool.id.empty()) tool.id = "call_" + std::to_string(index);
                if (const kernel::Json *function = call.find("function");
                    function && function->isObject()) {
                    const std::string name = stringField(*function, "name");
                    if (!name.empty()) tool.name = name;
                    if (!tool.started) {
                        tool.started = true;
                        m_streamedOutput = true;
                        StreamEvent start;
                        start.kind = StreamEventKind::ToolCallStart;
                        start.callId = tool.id;
                        start.name = tool.name;
                        out.push_back(std::move(start));
                    }
                    const std::string args = stringField(*function, "arguments");
                    if (!args.empty()) {
                        tool.arguments += args;
                        m_streamedOutput = true;
                        StreamEvent deltaEv;
                        deltaEv.kind = StreamEventKind::ToolCallDelta;
                        deltaEv.callId = tool.id;
                        deltaEv.name = tool.name;
                        deltaEv.argumentsDelta = args;
                        out.push_back(std::move(deltaEv));
                    }
                }
            }
        }
    }
    return out;
}

LlmStreamResult OpenAiCompletionsStream::finish() const {
    LlmStreamResult result;
    result.ok = !m_errorSet;
    result.stopReason = m_stopReason;
    result.usage = m_usage;
    result.error = m_error;
    result.errorClass = m_errorClass;
    result.streamedOutput = m_streamedOutput;
    if (m_refusal.empty() && result.stopReason.empty()) result.stopReason = "end_turn";
    if (!m_refusal.empty() && result.stopReason.empty()) result.stopReason = "refusal";
    if (!m_reasoning.empty()) {
        result.blocks.push_back(kernel::objectOf(
            {{"type", kernel::Json("thinking")}, {"thinking", kernel::Json(m_reasoning)}}));
    }
    if (!m_text.empty()) {
        result.blocks.push_back(
            kernel::objectOf({{"type", kernel::Json("text")}, {"text", kernel::Json(m_text)}}));
    }
    if (!m_refusal.empty()) {
        result.blocks.push_back(
            kernel::objectOf({{"type", kernel::Json("text")}, {"text", kernel::Json(m_refusal)}}));
    }
    for (const int index : m_toolOrder) {
        const auto it = m_tools.find(index);
        if (it == m_tools.end()) continue;
        const auto &tool = it->second;
        if (tool.id.empty()) continue;
        kernel::Json input = kernel::Json::object();
        if (!tool.arguments.empty()) {
            auto parsed = kernel::parseJson(tool.arguments);
            if (parsed) input = *parsed;
        }
        result.blocks.push_back(kernel::objectOf({{"type", kernel::Json("tool_use")},
                                                  {"id", kernel::Json(tool.id)},
                                                  {"name", kernel::Json(tool.name)},
                                                  {"input", input}}));
    }
    return result;
}

}  // namespace thinking::runtime::llm
