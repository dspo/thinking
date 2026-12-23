#include <algorithm>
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

void setResponseError(OpenAiResponsesStream *stream, const kernel::Json &error,
                      std::string *message, std::string *errorClass, bool *errorSet) {
    (void)stream;
    *errorSet = true;
    *message = stringField(error, "message");
    if (message->empty()) *message = "provider stream error";
    *errorClass = stringField(error, "code");
    if (errorClass->empty()) *errorClass = stringField(error, "type");
}

}  // namespace

void OpenAiResponsesStream::handleCompletedResponse(const kernel::Json &response) {
    if (const kernel::Json *usage = response.find("usage"); usage && usage->isObject()) {
        m_usage.input = intField(*usage, "input_tokens", m_usage.input);
        m_usage.output = intField(*usage, "output_tokens", m_usage.output);
        if (const kernel::Json *details = usage->find("input_tokens_details");
            details && details->isObject()) {
            m_usage.cacheRead = intField(*details, "cached_tokens", m_usage.cacheRead);
        }
    }
    const kernel::Json *output = response.find("output");
    bool hasFunctionCall = false;
    if (output && output->isArray()) {
        for (const auto &item : output->asArray()) {
            if (!item.isObject()) continue;
            const std::string type = stringField(item, "type");
            if (type == "reasoning") {
                const std::string id = stringField(item, "id");
                if (id.empty() || std::ranges::find(m_reasoningIds, id) == m_reasoningIds.end()) {
                    if (!id.empty()) m_reasoningIds.push_back(id);
                    m_reasoningItems.push_back(item);
                }
            } else if (type == "function_call") {
                hasFunctionCall = true;
                const std::string callId = stringField(item, "call_id");
                const std::string itemId = stringField(item, "id");
                bool found = false;
                for (auto &[key, tool] : m_toolsByItem) {
                    if ((!callId.empty() && tool.callId == callId) ||
                        (!itemId.empty() && tool.itemId == itemId)) {
                        if (tool.name.empty()) tool.name = stringField(item, "name");
                        if (tool.arguments.empty()) tool.arguments = stringField(item, "arguments");
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    ToolState tool;
                    tool.itemId = itemId;
                    tool.callId = callId.empty() ? itemId : callId;
                    tool.name = stringField(item, "name");
                    tool.arguments = stringField(item, "arguments");
                    tool.started = true;
                    const std::string key = !itemId.empty() ? itemId : tool.callId;
                    m_itemToKey[key] = key;
                    m_toolsByItem[key] = tool;
                    m_toolOrder.push_back(key);
                }
            } else if (type == "message") {
                if (m_text.empty() && m_refusal.empty()) {
                    if (const kernel::Json *content = item.find("content");
                        content && content->isArray()) {
                        for (const auto &part : content->asArray()) {
                            if (!part.isObject()) continue;
                            const std::string partType = stringField(part, "type");
                            if (partType == "output_text" || partType == "text") {
                                m_text += stringField(part, "text");
                            } else if (partType == "refusal") {
                                m_refusal += stringField(part, "refusal");
                            }
                        }
                    }
                }
            }
        }
    }
    if (m_stopReason.empty()) {
        if (!m_refusal.empty())
            m_stopReason = "refusal";
        else if (hasFunctionCall)
            m_stopReason = "tool_use";
        else
            m_stopReason = "end_turn";
    }
    if (const kernel::Json *incomplete = response.find("incomplete_details");
        incomplete && incomplete->isObject()) {
        const std::string reason = stringField(*incomplete, "reason");
        if (reason == "max_output_tokens")
            m_stopReason = "max_tokens";
        else if (reason == "content_filter")
            m_stopReason = "refusal";
    }
}

std::vector<StreamEvent> OpenAiResponsesStream::consume(const SseEvent &event) {
    std::vector<StreamEvent> out;
    auto parsed = kernel::parseJson(event.data);
    if (!parsed || !parsed->isObject()) return out;
    const kernel::Json &data = *parsed;
    std::string type = event.event;
    if (const kernel::Json *t = data.find("type"); t && t->isString()) type = t->asString();

    if (type == "response.output_text.delta") {
        const std::string delta = stringField(data, "delta");
        if (!delta.empty()) {
            m_streamedOutput = true;
            m_text += delta;
            StreamEvent ev;
            ev.kind = StreamEventKind::TextDelta;
            ev.text = delta;
            out.push_back(std::move(ev));
        }
    } else if (type == "response.refusal.delta") {
        const std::string delta = stringField(data, "delta");
        if (!delta.empty()) {
            m_streamedOutput = true;
            m_refusal += delta;
            StreamEvent ev;
            ev.kind = StreamEventKind::TextDelta;
            ev.text = delta;
            ev.data = kernel::objectOf({{"refusal", kernel::Json(true)}});
            out.push_back(std::move(ev));
        }
    } else if (type == "response.reasoning_summary_text.delta") {
        const std::string delta = stringField(data, "delta");
        if (!delta.empty()) {
            m_streamedOutput = true;
            if (!m_thinkingStarted) {
                m_thinkingStarted = true;
                StreamEvent start;
                start.kind = StreamEventKind::ThinkingStart;
                out.push_back(std::move(start));
            }
            m_reasoning += delta;
            StreamEvent ev;
            ev.kind = StreamEventKind::ThinkingDelta;
            ev.text = delta;
            out.push_back(std::move(ev));
        }
    } else if (type == "response.reasoning_summary_text.done") {
        if (m_thinkingStarted) {
            StreamEvent ev;
            ev.kind = StreamEventKind::ThinkingEnd;
            out.push_back(std::move(ev));
        }
    } else if (type == "response.output_item.added") {
        const kernel::Json *item = data.find("item");
        if (item && item->isObject() && stringField(*item, "type") == "function_call") {
            ToolState tool;
            tool.itemId = stringField(*item, "id");
            tool.callId = stringField(*item, "call_id");
            if (tool.callId.empty()) tool.callId = tool.itemId;
            tool.name = stringField(*item, "name");
            tool.started = true;
            const std::string key = tool.itemId.empty() ? tool.callId : tool.itemId;
            if (!m_toolsByItem.contains(key)) m_toolOrder.push_back(key);
            m_toolsByItem[key] = tool;
            if (!tool.itemId.empty()) m_itemToKey[tool.itemId] = key;
            m_streamedOutput = true;
            StreamEvent ev;
            ev.kind = StreamEventKind::ToolCallStart;
            ev.callId = tool.callId;
            ev.name = tool.name;
            out.push_back(std::move(ev));
        }
    } else if (type == "response.function_call_arguments.delta") {
        const std::string itemId = stringField(data, "item_id");
        const std::string delta = stringField(data, "delta");
        if (!itemId.empty() && !delta.empty()) {
            const auto keyIt = m_itemToKey.find(itemId);
            if (keyIt != m_itemToKey.end()) {
                auto &tool = m_toolsByItem[keyIt->second];
                tool.arguments += delta;
                m_streamedOutput = true;
                StreamEvent ev;
                ev.kind = StreamEventKind::ToolCallDelta;
                ev.callId = tool.callId;
                ev.name = tool.name;
                ev.argumentsDelta = delta;
                out.push_back(std::move(ev));
            }
        }
    } else if (type == "response.function_call_arguments.done") {
        const std::string itemId = stringField(data, "item_id");
        const std::string arguments = stringField(data, "arguments");
        if (!itemId.empty() && !arguments.empty()) {
            const auto keyIt = m_itemToKey.find(itemId);
            if (keyIt != m_itemToKey.end()) {
                auto &tool = m_toolsByItem[keyIt->second];
                if (tool.arguments.empty()) tool.arguments = arguments;
            }
        }
    } else if (type == "response.completed") {
        if (const kernel::Json *response = data.find("response");
            response && response->isObject()) {
            handleCompletedResponse(*response);
            if (const kernel::Json *usage = response->find("usage"); usage && usage->isObject()) {
                StreamEvent ev;
                ev.kind = StreamEventKind::Usage;
                ev.usage = m_usage;
                ev.data = *usage;
                out.push_back(std::move(ev));
            }
        }
        StreamEvent done;
        done.kind = StreamEventKind::Done;
        out.push_back(std::move(done));
    } else if (type == "response.failed") {
        if (const kernel::Json *response = data.find("response");
            response && response->isObject()) {
            if (const kernel::Json *error = response->find("error"); error && error->isObject()) {
                setResponseError(this, *error, &m_error, &m_errorClass, &m_errorSet);
            }
        }
        if (!m_errorSet) {
            m_errorSet = true;
            m_error = "response failed";
        }
        StreamEvent ev;
        ev.kind = StreamEventKind::Error;
        ev.text = m_error;
        ev.data = data;
        out.push_back(std::move(ev));
    } else if (type == "error") {
        if (const kernel::Json *error = data.find("error"); error && error->isObject()) {
            setResponseError(this, *error, &m_error, &m_errorClass, &m_errorSet);
        } else {
            setResponseError(this, data, &m_error, &m_errorClass, &m_errorSet);
        }
        StreamEvent ev;
        ev.kind = StreamEventKind::Error;
        ev.text = m_error;
        ev.data = data;
        out.push_back(std::move(ev));
    }
    return out;
}

LlmStreamResult OpenAiResponsesStream::finish() const {
    LlmStreamResult result;
    result.ok = !m_errorSet;
    result.stopReason = m_stopReason;
    result.usage = m_usage;
    result.error = m_error;
    result.errorClass = m_errorClass;
    result.streamedOutput = m_streamedOutput;
    if (result.stopReason.empty()) {
        if (!m_refusal.empty())
            result.stopReason = "refusal";
        else if (!m_toolsByItem.empty())
            result.stopReason = "tool_use";
        else
            result.stopReason = "end_turn";
    }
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
    for (const auto &key : m_toolOrder) {
        const auto it = m_toolsByItem.find(key);
        if (it == m_toolsByItem.end()) continue;
        const auto &tool = it->second;
        kernel::Json input = kernel::Json::object();
        if (!tool.arguments.empty()) {
            auto parsed = kernel::parseJson(tool.arguments);
            if (parsed) input = *parsed;
        }
        result.blocks.push_back(kernel::objectOf({{"type", kernel::Json("tool_use")},
                                                  {"id", kernel::Json(tool.callId)},
                                                  {"name", kernel::Json(tool.name)},
                                                  {"input", input}}));
    }
    if (!m_reasoningItems.empty()) {
        kernel::Json::Array items;
        for (const auto &item : m_reasoningItems) items.push_back(item);
        const kernel::Json block = kernel::objectOf({{"type", kernel::Json("provider_state")},
                                                     {"provider", kernel::Json("openai-responses")},
                                                     {"items", kernel::Json(std::move(items))}});
        result.blocks.push_back(block);
        result.providerState = block;
    }
    return result;
}

}  // namespace thinking::runtime::llm
