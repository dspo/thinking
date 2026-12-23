#pragma once

#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"

namespace thinking::runtime {

struct EffectContext {
    std::string sessionId;
    std::string taskId;
    std::string cwd;
    std::string accessMode = "full";
    std::vector<std::string> writableRoots;
    std::function<bool()> cancelled;
    std::function<bool()> paused;
};

class EffectProvider {
public:
    virtual ~EffectProvider() = default;
    [[nodiscard]] virtual std::expected<kernel::Json, kernel::Error> perform(
        const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const = 0;
};

}  // namespace thinking::runtime
