#include "runtime/llm/anthropic.h"

#include <string>
#include <utility>

#include "kernel/common/json.h"

namespace thinking::runtime::llm {

namespace {

std::int64_t intField(const kernel::Json &obj, std::string_view key, std::int64_t fallback = 0) {
    const kernel::Json *value = obj.find(key);
    return value && value->isInt() ? value->asInt() : fallback;
}

void updateUsage(StreamUsage *usage, const kernel::Json &usageJson) {
    if (!usageJson.isObject()) return;
    usage->input = intField(usageJson, "input_tokens", usage->input);
    usage->output = intField(usageJson, "output_tokens", usage->output);
    usage->cacheRead = intField(usageJson, "cache_read_input_tokens", usage->cacheRead);
    usage->cacheWrite = intField(usageJson, "cache_creation_input_tokens", usage->cacheWrite);
    if (const kernel::Json *creation = usageJson.find("cache_creation");
        creation && creation->isObject()) {
        usage->cacheWrite1h = intField(*creation, "ephemeral_1h_input_tokens", usage->cacheWrite1h);
    }
}

}  // namespace

std::vector<StreamEvent> AnthropicStream::consume(const SseEvent &event) {
    std::vector<StreamEvent> out;
    auto parsed = kernel::parseJson(event.data);
    if (!parsed || !parsed->isObject()) return out;
    const kernel::Json &data = *parsed;
    std::string type = event.event;
    if (const kernel::Json *t = data.find("type"); t && t->isString()) type = t->asString();

    if (type == "message_start") {
        if (const kernel::Json *message = data.find("message"); message && message->isObject()) {
            if (const kernel::Json *usage = message->find("usage")) {
                updateUsage(&m_usage, *usage);
            }
        }
        StreamEvent ev;
        ev.kind = StreamEventKind::MessageStart;
        ev.data = data;
        ev.usage = m_usage;
        out.push_back(std::move(ev));
    } else if (type == "content_block_start") {
        const int index = static_cast<int>(intField(data, "index", -1));
        const kernel::Json *block = data.find("content_block");
        if (index < 0 || !block || !block->isObject()) return out;
        BlockState state;
        const kernel::Json *btype = block->find("type");
        state.type = btype && btype->isString() ? btype->asString() : "text";
        if (const kernel::Json *text = block->find("text"); text && text->isString()) {
            state.text = text->asString();
        }
        if (const kernel::Json *thinking = block->find("thinking");
            thinking && thinking->isString()) {
            state.thinking = thinking->asString();
        }
        if (const kernel::Json *signature = block->find("signature");
            signature && signature->isString()) {
            state.signature = signature->asString();
        }
        if (const kernel::Json *redacted = block->find("data"); redacted && redacted->isString()) {
            state.redactedData = redacted->asString();
        }
        if (const kernel::Json *id = block->find("id"); id && id->isString()) {
            state.callId = id->asString();
        }
        if (const kernel::Json *name = block->find("name"); name && name->isString()) {
            state.name = name->asString();
        }
        if (const kernel::Json *input = block->find("input"); input) {
            state.initialInput = *input;
            state.hasInitialInput = true;
        }
        m_blocks[index] = std::move(state);
        if (m_blocks[index].type == "thinking") {
            StreamEvent ev;
            ev.kind = StreamEventKind::ThinkingStart;
            ev.blockIndex = index;
            out.push_back(std::move(ev));
            if (!m_blocks[index].thinking.empty()) {
                m_streamedOutput = true;
                StreamEvent delta;
                delta.kind = StreamEventKind::ThinkingDelta;
                delta.blockIndex = index;
                delta.text = m_blocks[index].thinking;
                out.push_back(std::move(delta));
            }
        } else if (m_blocks[index].type == "text" && !m_blocks[index].text.empty()) {
            m_streamedOutput = true;
            StreamEvent ev;
            ev.kind = StreamEventKind::TextDelta;
            ev.blockIndex = index;
            ev.text = m_blocks[index].text;
            out.push_back(std::move(ev));
        } else if (m_blocks[index].type == "tool_use") {
            m_streamedOutput = true;
            StreamEvent ev;
            ev.kind = StreamEventKind::ToolCallStart;
            ev.blockIndex = index;
            ev.callId = m_blocks[index].callId;
            ev.name = m_blocks[index].name;
            out.push_back(std::move(ev));
        }
    } else if (type == "content_block_delta") {
        const int index = static_cast<int>(intField(data, "index", -1));
        const kernel::Json *delta = data.find("delta");
        auto it = m_blocks.find(index);
        if (!delta || !delta->isObject() || it == m_blocks.end()) return out;
        const kernel::Json *dtype = delta->find("type");
        const std::string deltaType = dtype && dtype->isString() ? dtype->asString() : "";
        if (deltaType == "text_delta") {
            const kernel::Json *text = delta->find("text");
            if (text && text->isString() && !text->asString().empty()) {
                m_streamedOutput = true;
                it->second.text += text->asString();
                StreamEvent ev;
                ev.kind = StreamEventKind::TextDelta;
                ev.blockIndex = index;
                ev.text = text->asString();
                out.push_back(std::move(ev));
            }
        } else if (deltaType == "thinking_delta") {
            const kernel::Json *thinking = delta->find("thinking");
            if (thinking && thinking->isString() && !thinking->asString().empty()) {
                m_streamedOutput = true;
                it->second.thinking += thinking->asString();
                StreamEvent ev;
                ev.kind = StreamEventKind::ThinkingDelta;
                ev.blockIndex = index;
                ev.text = thinking->asString();
                out.push_back(std::move(ev));
            }
        } else if (deltaType == "signature_delta") {
            const kernel::Json *signature = delta->find("signature");
            if (signature && signature->isString()) it->second.signature += signature->asString();
        } else if (deltaType == "input_json_delta") {
            const kernel::Json *partial = delta->find("partial_json");
            if (partial && partial->isString() && !partial->asString().empty()) {
                m_streamedOutput = true;
                it->second.partialInput += partial->asString();
                StreamEvent ev;
                ev.kind = StreamEventKind::ToolCallDelta;
                ev.blockIndex = index;
                ev.callId = it->second.callId;
                ev.name = it->second.name;
                ev.argumentsDelta = partial->asString();
                out.push_back(std::move(ev));
            }
        }
    } else if (type == "content_block_stop") {
        const int index = static_cast<int>(intField(data, "index", -1));
        auto it = m_blocks.find(index);
        if (it != m_blocks.end() && it->second.type == "thinking") {
            StreamEvent ev;
            ev.kind = StreamEventKind::ThinkingEnd;
            ev.blockIndex = index;
            ev.signature = it->second.signature;
            out.push_back(std::move(ev));
        }
    } else if (type == "message_delta") {
        if (const kernel::Json *delta = data.find("delta"); delta && delta->isObject()) {
            if (const kernel::Json *stop = delta->find("stop_reason"); stop && stop->isString()) {
                m_stopReason = stop->asString();
            }
        }
        if (const kernel::Json *usage = data.find("usage")) updateUsage(&m_usage, *usage);
        StreamEvent ev;
        ev.kind = StreamEventKind::Usage;
        ev.usage = m_usage;
        ev.data = data;
        out.push_back(std::move(ev));
    } else if (type == "message_stop") {
        StreamEvent ev;
        ev.kind = StreamEventKind::Done;
        out.push_back(std::move(ev));
    } else if (type == "error") {
        m_errorSet = true;
        if (const kernel::Json *error = data.find("error"); error && error->isObject()) {
            if (const kernel::Json *message = error->find("message");
                message && message->isString()) {
                m_error = message->asString();
            }
            if (const kernel::Json *etype = error->find("type"); etype && etype->isString()) {
                m_errorClass = etype->asString();
            }
        }
        if (m_error.empty()) m_error = "provider stream error";
        StreamEvent ev;
        ev.kind = StreamEventKind::Error;
        ev.data = data;
        ev.text = m_error;
        out.push_back(std::move(ev));
    } else if (type == "provider_state") {
        m_providerState = data;
        StreamEvent ev;
        ev.kind = StreamEventKind::ProviderState;
        ev.data = data;
        out.push_back(std::move(ev));
    }
    return out;
}

LlmStreamResult AnthropicStream::finish() const {
    LlmStreamResult result;
    result.ok = !m_errorSet;
    result.stopReason = m_stopReason;
    result.usage = m_usage;
    result.providerState = m_providerState;
    result.error = m_error;
    result.errorClass = m_errorClass;
    result.streamedOutput = m_streamedOutput;
    for (const auto &[index, block] : m_blocks) {
        (void)index;
        if (block.type == "text") {
            result.blocks.push_back(kernel::objectOf(
                {{"type", kernel::Json("text")}, {"text", kernel::Json(block.text)}}));
        } else if (block.type == "thinking") {
            kernel::Json::Object obj{{"type", kernel::Json("thinking")},
                                     {"thinking", kernel::Json(block.thinking)}};
            if (!block.signature.empty()) obj.emplace("signature", kernel::Json(block.signature));
            result.blocks.emplace_back(std::move(obj));
        } else if (block.type == "redacted_thinking") {
            result.blocks.push_back(kernel::objectOf({{"type", kernel::Json("redacted_thinking")},
                                                      {"data", kernel::Json(block.redactedData)}}));
        } else if (block.type == "tool_use") {
            kernel::Json input = block.initialInput;
            if (!block.partialInput.empty()) {
                auto parsed = kernel::parseJson(block.partialInput);
                input = parsed ? *parsed : kernel::Json(block.partialInput);
            }
            result.blocks.push_back(kernel::objectOf({{"type", kernel::Json("tool_use")},
                                                      {"id", kernel::Json(block.callId)},
                                                      {"name", kernel::Json(block.name)},
                                                      {"input", input}}));
        }
    }
    return result;
}

}  // namespace thinking::runtime::llm
