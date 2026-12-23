#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "kernel/common/json.h"

namespace thinking::runtime::llm {

enum class StreamEventKind {
    MessageStart,
    TextDelta,
    ThinkingStart,
    ThinkingDelta,
    ThinkingEnd,
    ToolCallStart,
    ToolCallDelta,
    MessageEnd,
    Usage,
    Error,
    Done,
    ProviderState,
};

struct StreamUsage {
    std::int64_t input = 0;
    std::int64_t output = 0;
    std::int64_t cacheRead = 0;
    std::int64_t cacheWrite = 0;
    std::int64_t cacheWrite1h = 0;
    std::optional<std::int64_t> costMicros;
};

struct StreamEvent {
    StreamEventKind kind = StreamEventKind::TextDelta;
    std::string text;
    std::string callId;
    std::string name;
    std::string argumentsDelta;
    std::string signature;
    std::int64_t blockIndex = -1;
    kernel::Json data = kernel::Json::object();
    StreamUsage usage;
};

struct LlmStreamResult {
    bool ok = true;
    std::string stopReason;
    std::vector<kernel::Json> blocks;
    StreamUsage usage;
    std::optional<kernel::Json> providerState;
    std::string error;
    std::string errorClass;
    std::optional<std::int64_t> status;
    std::string errorBody;
    bool streamedOutput = false;
    std::vector<StreamEvent> events;
};

}  // namespace thinking::runtime::llm
