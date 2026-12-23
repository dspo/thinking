#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "kernel/signal/signals.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

// 所有权树派生：owner 指向父 taskId（缺失/孤儿按 root）。
[[nodiscard]] std::vector<std::string> childTaskIds(const SessionState &state,
                                                    std::string_view parentTaskId);
[[nodiscard]] std::vector<std::string> ownershipPostOrder(const SessionState &state,
                                                          std::string_view rootTaskId);
[[nodiscard]] std::vector<std::string> ownedSessionIds(const SessionState &state,
                                                       std::string_view taskId);
[[nodiscard]] bool allOwnedTerminal(const SessionState &state, std::string_view taskId,
                                    const SessionTerminalFn &sessionTerminal = {});
[[nodiscard]] bool isTerminalStatus(std::string_view status);

}  // namespace thinking::kernel
