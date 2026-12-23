#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "runtime/effect/provider.h"
#include "runtime/llm/event.h"
#include "runtime/llm/transport.h"

namespace thinking::runtime::llm {

using LlmLiveFn = std::function<void(std::string_view target, std::string_view append)>;

struct LlmStreamRequest {
    std::string url;
    std::vector<std::string> headers;
    std::string body;
    std::string model;
    std::string provider;
    std::string wire = "anthropic-messages";
    std::int64_t timeoutMs = 120000;
};

class LlmStream {
public:
    explicit LlmStream(LlmLiveFn live = {});

    [[nodiscard]] std::expected<LlmStreamResult, kernel::Error> stream(
        const LlmStreamRequest &request, const std::function<bool()> &cancelled = {},
        const std::function<bool()> &paused = {});
    void shutdown();
    [[nodiscard]] bool isShutdown() const;

private:
    LlmTransport m_transport;
    LlmLiveFn m_live;
};

class LlmStreamProvider final : public EffectProvider {
public:
    explicit LlmStreamProvider(LlmLiveFn live = {});

    [[nodiscard]] std::expected<kernel::Json, kernel::Error> perform(
        const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const override;
    void shutdown();

private:
    mutable LlmStream m_stream;
    mutable std::mutex m_mutex;
};

}  // namespace thinking::runtime::llm
