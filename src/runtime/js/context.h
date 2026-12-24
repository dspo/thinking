#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "runtime/js/limits.h"

namespace thinking::runtime::js {

struct EvalHooks {
    std::string taskId;
    std::string sessionId;
    std::string phase;
    kernel::Json checkpoint;
    kernel::Json sessionSnapshot = kernel::Json::object();
    kernel::Json config = kernel::Json::object();
    std::int64_t nowMs = 0;
    std::function<kernel::Json(const std::string &kind, const kernel::Json &args,
                               const std::string &replayClass)>
        effect;
    std::function<bool()> cancelled;
    std::function<std::int64_t()> sessionSeq;
    std::function<std::int64_t(const std::string &phase)> nextEffectOrdinal;
    // 可选即时事件钩子（invoke 命令的 ctx.emit）：在 step 尚未提交时即把事件交给宿主队列。
    std::function<void(const std::string &type, const kernel::Json &payload)> onEvent;
    std::vector<kernel::Op> *draftOps = nullptr;
    std::vector<kernel::Json> *logs = nullptr;
};

struct EvalOutput {
    kernel::Json value;
    std::int64_t nowMs = 0;
    std::uint64_t classId = 0;
};

[[nodiscard]] std::expected<EvalOutput, kernel::Error> evaluateScript(const std::string &source,
                                                                      const EvalHooks &hooks,
                                                                      const JsLimits &limits,
                                                                      bool wrapAsync);
[[nodiscard]] std::expected<EvalOutput, kernel::Error> evaluateModule(const std::string &source,
                                                                      const EvalHooks &hooks,
                                                                      const JsLimits &limits);

}  // namespace thinking::runtime::js
