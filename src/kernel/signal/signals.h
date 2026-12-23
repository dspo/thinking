#pragma once

#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "kernel/state/state.h"

namespace thinking::kernel {

using SessionTerminalFn = std::function<bool(std::string_view)>;

[[nodiscard]] bool waitTokenSatisfied(const SessionState &state, std::string_view token,
                                      const SessionTerminalFn &sessionTerminal = {});

[[nodiscard]] bool waitingSatisfied(const SessionState &state,
                                    const std::vector<std::string> &waitingOn,
                                    const SessionTerminalFn &sessionTerminal = {});

// 信号 latest-wins 由 fold 保证；这里提供查询 helper。
[[nodiscard]] const SignalRecord *findSignal(const SessionState &state, std::string_view key);

}  // namespace thinking::kernel
