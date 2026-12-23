#pragma once

#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/error.h"
#include "kernel/common/json.h"

namespace thinking::kernel {

enum class ReplayClass { Pure, Idempotent, AtMostOnce };
enum class OnUncertain { Ask, Skip, Retry };

struct EffectCallOptions {
    ReplayClass cls = ReplayClass::Pure;
    OnUncertain onUncertain = OnUncertain::Ask;
};

struct EffectExecution {
    bool ok = true;
    Json value;
    std::string error;
};

struct EffectCallResult {
    bool ok = true;
    bool hit = false;
    bool executed = false;
    bool uncertain = false;
    bool skipped = false;
    Json value;
    std::string error;
    std::string key;
    std::string kind;
};

using EffectPerformFn = std::function<EffectExecution(const std::string &kind, const Json &args,
                                                      const std::string &key)>;
using EffectCommitFn = std::function<std::expected<void, Error>(std::vector<Op>)>;

[[nodiscard]] const char *replayClassName(ReplayClass cls) noexcept;
[[nodiscard]] ReplayClass parseReplayClass(const std::string &value);

}  // namespace thinking::kernel
