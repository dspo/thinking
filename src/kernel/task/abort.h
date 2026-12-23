#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/error.h"
#include "kernel/signal/signals.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

using OwnershipCommitFn = std::function<std::expected<void, Error>(std::vector<Op>)>;
using StepCancelFn =
    std::function<void(std::string_view taskId, int attempt, std::function<void()> onSettled)>;

struct AbortProgress {
    bool done = false;
    std::vector<std::string> abortedIds;
    std::vector<std::string> waitingFor;
};

// 自底向上 abort 协调器：非 running 物立即 fail(aborted)；running 先 cancelStep 等落定，
// 再 fail(aborted)；completing 等所有物（子任务/子会话）终态后 fail。
class AbortCoordinator {
public:
    AbortCoordinator(SessionState *state, OwnershipCommitFn commit, StepCancelFn cancelStep = {},
                     SessionTerminalFn sessionTerminal = {});

    [[nodiscard]] std::expected<AbortProgress, Error> requestAbort(std::string_view taskId);
    [[nodiscard]] std::expected<AbortProgress, Error> onStepSettled(std::string_view taskId,
                                                                    int attempt);
    [[nodiscard]] std::expected<AbortProgress, Error> advance();
    [[nodiscard]] bool isAbortPending(std::string_view taskId) const;
    [[nodiscard]] const std::vector<std::string> &abortedIds() const { return m_aborted; }

private:
    [[nodiscard]] std::expected<AbortProgress, Error> process();
    [[nodiscard]] AbortProgress progress() const;
    [[nodiscard]] std::vector<std::string> subtreePostOrder() const;

    SessionState *m_state;
    OwnershipCommitFn m_commit;
    StepCancelFn m_cancelStep;
    SessionTerminalFn m_sessionTerminal;
    std::string m_root;
    std::map<std::string, int> m_waiting;
    std::vector<std::pair<std::string, int>> m_deferred;
    std::vector<std::string> m_aborted;
    std::optional<Error> m_callbackError;
    bool m_inAdvance = false;
    void handleSettledCallback(const std::string &taskId, int attempt);
};

}  // namespace thinking::kernel
