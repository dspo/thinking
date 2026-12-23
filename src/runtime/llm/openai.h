#pragma once

#include <map>
#include <string>
#include <vector>

#include "runtime/llm/event.h"
#include "runtime/llm/sse_parser.h"

namespace thinking::runtime::llm {

class OpenAiCompletionsStream {
public:
    std::vector<StreamEvent> consume(const SseEvent &event);
    [[nodiscard]] LlmStreamResult finish() const;
    [[nodiscard]] bool streamedOutput() const { return m_streamedOutput; }
    [[nodiscard]] bool hasError() const { return m_errorSet; }

private:
    struct ToolState {
        std::string id;
        std::string name;
        std::string arguments;
        bool started = false;
    };
    std::string m_text;
    std::string m_reasoning;
    std::string m_refusal;
    std::string m_stopReason;
    StreamUsage m_usage;
    std::map<int, ToolState> m_tools;
    std::vector<int> m_toolOrder;
    bool m_streamedOutput = false;
    bool m_thinkingStarted = false;
    bool m_errorSet = false;
    std::string m_error;
    std::string m_errorClass;
};

class OpenAiResponsesStream {
public:
    std::vector<StreamEvent> consume(const SseEvent &event);
    [[nodiscard]] LlmStreamResult finish() const;
    [[nodiscard]] bool streamedOutput() const { return m_streamedOutput; }
    [[nodiscard]] bool hasError() const { return m_errorSet; }

private:
    struct ToolState {
        std::string itemId;
        std::string callId;
        std::string name;
        std::string arguments;
        bool started = false;
    };
    std::string m_text;
    std::string m_refusal;
    std::string m_reasoning;
    std::string m_stopReason;
    StreamUsage m_usage;
    std::map<std::string, ToolState> m_toolsByItem;
    std::vector<std::string> m_toolOrder;
    std::map<std::string, std::string> m_itemToKey;
    std::vector<kernel::Json> m_reasoningItems;
    std::vector<std::string> m_reasoningIds;
    bool m_streamedOutput = false;
    bool m_thinkingStarted = false;
    bool m_errorSet = false;
    std::string m_error;
    std::string m_errorClass;
    void handleCompletedResponse(const kernel::Json &response);
};

}  // namespace thinking::runtime::llm
