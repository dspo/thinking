#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include "kernel/common/json.h"
#include "kernel/state/entry.h"
#include "thinking/export.h"

namespace thinking {

namespace {

using kernel::Json;

const Json *findField(const Json &object, std::string_view key) {
    return object.isObject() ? object.find(key) : nullptr;
}

std::string stringOr(const Json *value, std::string_view fallback = "") {
    return value != nullptr && value->isString() ? value->asString() : std::string(fallback);
}

std::string contentText(const Json &content) {
    if (content.isString()) return content.asString();
    if (!content.isArray()) return kernel::canonical(content);
    std::string out;
    for (const auto &block : content.asArray()) {
        if (!block.isObject()) continue;
        const std::string type = stringOr(block.find("type"));
        if (type == "text") {
            if (!out.empty()) out += "\n";
            out += stringOr(block.find("text"));
        } else if (type == "image") {
            if (!out.empty()) out += "\n";
            out += "[image: " + stringOr(block.find("mimeType"), "image") + "]";
        } else if (type == "thinking") {
            if (!out.empty()) out += "\n";
            out += "[thinking]";
        } else if (type == "redacted_thinking") {
            if (!out.empty()) out += "\n";
            out += "[redacted thinking]";
        } else if (type == "tool_result") {
            if (!out.empty()) out += "\n";
            const Json *nested = block.find("content");
            if (nested != nullptr) out += contentText(*nested);
        }
    }
    return out;
}

std::string renderAssistantBlocks(const Json &body) {
    const Json *message = findField(body, "message");
    const Json *content = message != nullptr ? findField(*message, "content") : nullptr;
    if (content == nullptr) return "";
    if (content->isString()) return content->asString();
    if (!content->isArray()) return "";
    std::string out;
    auto push = [&out](std::string part) {
        if (part.empty()) return;
        if (!out.empty()) out += "\n\n";
        out += part;
    };
    for (const auto &block : content->asArray()) {
        if (!block.isObject()) continue;
        const std::string type = stringOr(block.find("type"));
        if (type == "text") {
            push(stringOr(block.find("text")));
        } else if (type == "thinking") {
            const std::string thinking = stringOr(block.find("thinking"));
            push("<details><summary>Thinking</summary>\n\n" + thinking + "\n\n</details>");
        } else if (type == "redacted_thinking") {
            push("<details><summary>Thinking (redacted)</summary></details>");
        } else if (type == "image") {
            push("[image: " + stringOr(block.find("mimeType"), "image") + "]");
        } else if (type == "tool_use") {
            const std::string name = stringOr(block.find("name"), "tool");
            const std::string id = stringOr(block.find("id"));
            const Json *input = block.find("input");
            push("**Tool call:** `" + name + "`" + (id.empty() ? "" : " (`" + id + "`)") +
                 "\n\n```json\n" + (input != nullptr ? kernel::canonical(*input) : "{}") + "\n```");
        } else if (type == "provider_state") {
            push("_[provider state: " + stringOr(block.find("provider"), "unknown") + "]_");
        }
    }
    return out;
}

std::string renderUserContent(const Json &body) {
    const Json *message = findField(body, "message");
    const Json *content = message != nullptr ? findField(*message, "content") : nullptr;
    return content != nullptr ? contentText(*content) : "";
}

std::string usageLine(const Json &usage) {
    if (!usage.isObject()) return "";
    auto intField = [&usage](std::string_view name) -> std::int64_t {
        const Json *value = usage.find(name);
        return value != nullptr && value->isInt() ? value->asInt() : 0;
    };
    std::string line = "input=" + std::to_string(intField("input")) +
                       " output=" + std::to_string(intField("output")) +
                       " cacheRead=" + std::to_string(intField("cacheRead")) +
                       " cacheWrite=" + std::to_string(intField("cacheWrite"));
    if (findField(usage, "contextTokens") != nullptr) {
        line += " contextTokens=" + std::to_string(intField("contextTokens"));
    }
    if (findField(usage, "costMicros") != nullptr) {
        line += " costMicros=" + std::to_string(intField("costMicros"));
    }
    return line;
}

std::string renderEntry(const kernel::Entry &entry) {
    const Json &body = entry.body;
    if (entry.kind == "user") {
        const std::string text = renderUserContent(body);
        return "## User\n\n" + (text.empty() ? "_(empty)_" : text);
    }
    if (entry.kind == "assistant") {
        const std::string blocks = renderAssistantBlocks(body);
        return "## Assistant\n\n" + (blocks.empty() ? "_(empty)_" : blocks);
    }
    if (entry.kind == "tool_result") {
        const std::string name = stringOr(body.find("name"), "tool_result");
        const std::string id = stringOr(body.find("toolUseId"));
        const bool isError = findField(body, "isError") != nullptr &&
                             body.find("isError")->isBool() && body.find("isError")->asBool();
        const Json *content = body.find("content");
        std::string text = content != nullptr ? contentText(*content) : "";
        return "### Tool result: " + name + (id.empty() ? "" : " (" + id + ")") +
               (isError ? " [error]" : "") + "\n\n" + (text.empty() ? "_(empty)_" : text);
    }
    if (entry.kind == "compaction") {
        return "---\n\n── compressed ──\n\n" + stringOr(body.find("summary")) + "\n\n---";
    }
    if (entry.kind == "context_edit") {
        std::string note = "_[context edit → " + stringOr(body.find("target"), "?");
        if (const Json *omit = body.find("omit");
            omit != nullptr && omit->isBool() && omit->asBool()) {
            note += " (omit)";
        }
        if (const Json *replacement = body.find("replacement");
            replacement != nullptr && replacement->isString()) {
            note += " (replacement: " + replacement->asString() + ")";
        }
        note += "]_";
        return note;
    }
    if (entry.kind == "custom") {
        const std::string type = stringOr(body.find("customType"), "custom");
        std::string line = "_[custom: " + type + "]";
        if (const Json *data = body.find("data"); data != nullptr && !data->isNull()) {
            line += " " + kernel::canonical(*data);
        }
        line += "_";
        return line;
    }
    if (entry.kind == "system") {
        const std::string text = stringOr(body.find("text"));
        return "## System\n\n" + (text.empty() ? "_(empty)_" : text);
    }
    if (entry.kind == "reset") {
        return "── reset: " + stringOr(body.find("reason")) + " ──";
    }
    if (entry.kind == "usage") {
        return "_[usage: " + usageLine(body) + "]_";
    }
    return "_[" + entry.kind + "]_";
}

}  // namespace

std::expected<std::string, kernel::Error> exportMarkdown(const kernel::SessionState &state,
                                                         std::string_view sessionId) {
    const auto metaIt = state.docs.find("meta");
    const Json *meta = metaIt != state.docs.end() && metaIt->second.value.isObject()
                           ? &metaIt->second.value
                           : nullptr;
    const std::string title = meta != nullptr
                                  ? stringOr(meta->find("title"), std::string(sessionId))
                                  : std::string(sessionId);
    std::string out = "# " + (title.empty() ? std::string(sessionId) : title) + "\n\n";
    out += "- sessionId: " + std::string(sessionId) + "\n";
    if (meta != nullptr) {
        if (const Json *cwd = meta->find("cwd"); cwd != nullptr && cwd->isString()) {
            out += "- cwd: " + cwd->asString() + "\n";
        }
    }
    const auto agentIt = state.docs.find("agent");
    if (agentIt != state.docs.end() && agentIt->second.value.isObject()) {
        const Json &agent = agentIt->second.value;
        const std::string provider = stringOr(agent.find("provider"));
        const std::string model = stringOr(agent.find("model"));
        if (!provider.empty() || !model.empty()) {
            out += "- model: " + provider + (provider.empty() || model.empty() ? "" : "/") + model +
                   "\n";
        }
        if (const Json *effort = agent.find("effort"); effort != nullptr && effort->isString()) {
            out += "- effort: " + effort->asString() + "\n";
        }
    }
    out += "\n";
    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it == state.entries.end()) continue;
        out += renderEntry(it->second);
        out += "\n\n";
    }
    const auto usageIt = state.docs.find("usage");
    if (usageIt != state.docs.end() && usageIt->second.value.isObject()) {
        out += "---\n\n**Usage:** " + usageLine(usageIt->second.value) + "\n";
    }
    return out;
}

}  // namespace thinking
