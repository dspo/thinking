#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "kernel/commit/ops.h"
#include "kernel/common/error.h"
#include "kernel/log/writer.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

using ClockFn = std::function<std::int64_t()>;

struct CommitOptions {
    std::optional<std::int64_t> ts;
};

class CommitBuilder {
public:
    CommitBuilder(LogWriter &writer, SessionState initial, ClockFn clock = {},
                  DocCatalog docs = {});

    [[nodiscard]] std::expected<CommitInfo, Error> commit(std::vector<Op> ops,
                                                          CommitOptions opts = {});

    [[nodiscard]] const SessionState &state() const { return m_state; }
    [[nodiscard]] SessionState &mutableState() { return m_state; }
    [[nodiscard]] const LogCommit &lastCommit() const { return m_lastCommit; }

private:
    LogWriter &m_writer;
    SessionState m_state;
    ClockFn m_clock;
    DocCatalog m_docs;
    std::mutex m_mutex;
    LogCommit m_lastCommit;
};

[[nodiscard]] std::int64_t systemNowMs();

}  // namespace thinking::kernel
