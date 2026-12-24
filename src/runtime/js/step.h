#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/error.h"
#include "kernel/common/json.h"

namespace thinking::runtime::js {

struct JsStepRequest {
    std::string taskId;
    std::string sessionId;
    std::string phase;
    int attempt = 0;
    kernel::Json checkpoint;
    kernel::Json sessionSnapshot = kernel::Json::object();
    kernel::Json config = kernel::Json::object();
    std::string script;
    std::int64_t nowMs = 0;
    std::int64_t timeoutMs = 0;
};

struct JsStepCallbacks {
    std::function<kernel::Json(const std::string &kind, const kernel::Json &args,
                               const std::string &replayClass)>
        effect;
    std::function<bool()> cancelled;
    std::function<std::int64_t()> sessionSeq;
    // 返回指定 phase（空串=当前 phase）下一个尚未使用的 effect ordinal；
    // 当前 phase 反映本 step 已消耗的真实计数，跨 phase 从会话快照计算。
    std::function<std::int64_t(const std::string &phase)> nextEffectOrdinal;
    std::function<void(const std::string &type, const kernel::Json &payload)> onEvent;
};

struct JsStepOutput {
    kernel::Json outcome;
    std::vector<kernel::Op> draftOps;
    std::vector<kernel::Json> logs;
    std::int64_t nowMs = 0;
};

[[nodiscard]] std::expected<void, kernel::Error> validateOutcomeJson(const kernel::Json &outcome);

}  // namespace thinking::runtime::js
