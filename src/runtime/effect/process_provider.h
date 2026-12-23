#pragma once

#include <expected>
#include <functional>
#include <string>
#include <string_view>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "runtime/effect/provider.h"

namespace thinking::runtime {

using ProcessChunkFn = std::function<void(std::string_view stream, std::string_view chunk)>;

[[nodiscard]] std::string truncateProcessOutput(std::string_view text);

class ProcessProvider final : public EffectProvider {
public:
    explicit ProcessProvider(ProcessChunkFn onChunk = {});

    [[nodiscard]] std::expected<kernel::Json, kernel::Error> perform(
        const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const override;

private:
    ProcessChunkFn m_onChunk;
};

}  // namespace thinking::runtime
