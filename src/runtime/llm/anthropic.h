#pragma once

#include <map>
#include <string>
#include <vector>

#include "runtime/llm/event.h"
#include "runtime/llm/sse_parser.h"

namespace thinking::runtime::llm {

class AnthropicStream {
public:
    std::vector<StreamEvent> consume(const SseEvent &event);
    [[nodiscard]] LlmStreamResult finish() const;
    [[nodiscard]] bool streamedOutput() const { return m_streamedOutput; }
    [[nodiscard]] bool hasError() const { return m_errorSet; }

private:
    struct BlockState {
        std::string type;
        std::string text;
        std::string thinking;
        std::string signature;
        std::string redactedData;
        std::string callId;
        std::string name;
        std::string partialInput;
        kernel::Json initialInput = kernel::Json::object();
        bool hasInitialInput = false;
    };
    std::map<int, BlockState> m_blocks;
    std::string m_stopReason;
    StreamUsage m_usage;
    bool m_streamedOutput = false;
    bool m_errorSet = false;
    std::string m_error;
    std::string m_errorClass;
    std::optional<kernel::Json> m_providerState;
};

}  // namespace thinking::runtime::llm
