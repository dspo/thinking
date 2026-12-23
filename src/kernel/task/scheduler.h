#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/error.h"
#include "kernel/signal/signals.h"
#include "kernel/state/state.h"
#include "kernel/task/step.h"

namespace thinking::kernel {

struct WakeState {
    bool active = false;
    std::optional<std::int64_t> at;
};

[[nodiscard]] WakeState wakeState(const SessionState &state, int inFlightEffects = 0);

struct SchedulerOptions {
    int maxParallel = 8;
    std::string sessionId;
};

using SchedulerCommitFn = std::function<std::expected<void, Error>(std::vector<Op>)>;

class Scheduler {
public:
    Scheduler(SessionState *state, SchedulerCommitFn commit, SchedulerOptions options = {},
              SessionTerminalFn sessionTerminal = {});

    [[nodiscard]] std::expected<std::vector<StepRequest>, Error> pump(std::int64_t nowMs);

    void markCompleted(std::string_view taskId, int attempt);
    [[nodiscard]] bool isInFlight(std::string_view taskId, int attempt) const;
    [[nodiscard]] std::size_t inFlightCount() const { return m_inFlight.size(); }

private:
    void cleanupInFlight();
    [[nodiscard]] bool ownerReady(const TaskRecord &task) const;

    SessionState *m_state;
    SchedulerCommitFn m_commit;
    SchedulerOptions m_options;
    SessionTerminalFn m_sessionTerminal;
    std::map<std::string, int> m_inFlight;
};

}  // namespace thinking::kernel
