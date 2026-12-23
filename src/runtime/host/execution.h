#pragma once

#include "kernel/common/error.h"
#include "kernel/log/open.h"
#include "runtime/clock/clock.h"
#include "runtime/host/host_context.h"
#include "runtime/js/pool.h"

namespace thinking::runtime {

[[nodiscard]] bool isSessionTerminal(const kernel::SessionStore &store, std::string_view sessionId);

// 一次宿主运行时泵：枚举会话、调度就绪任务、执行扩展 phase、提交 outcome/effect。
// 返回 true 表示本次有状态推进（调用方应继续泵）。
[[nodiscard]] bool pumpHostSessions(HostCommandContext &context, kernel::SessionStore &store,
                                    Clock &clock, js::JsPool &pool);

[[nodiscard]] std::expected<kernel::Json, kernel::Error> invokeExtensionCommand(
    HostCommandContext &context, const std::string &sessionId, const std::string &command,
    const kernel::Json &args);

}  // namespace thinking::runtime
