#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"

namespace thinking::runtime::llm {

struct TransportRequest {
    std::string url;
    std::vector<std::string> headers;
    std::string body;
    std::int64_t timeoutMs = 120000;
    std::size_t maxResponseBytes = 64U << 20U;
};

struct TransportCallbacks {
    std::function<void(std::string_view)> onData;
    std::function<bool()> cancelled;
    std::function<bool()> paused;
};

struct TransportResult {
    std::int64_t status = 0;
    std::map<std::string, std::string> headers;
};

class LlmTransport {
public:
    LlmTransport();
    ~LlmTransport();
    LlmTransport(const LlmTransport &) = delete;
    LlmTransport &operator=(const LlmTransport &) = delete;
    LlmTransport(LlmTransport &&) = delete;
    LlmTransport &operator=(LlmTransport &&) = delete;

    [[nodiscard]] std::expected<TransportResult, kernel::Error> fetch(
        const TransportRequest &request, const TransportCallbacks &callbacks);
    void shutdown();
    [[nodiscard]] bool isShutdown() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace thinking::runtime::llm
