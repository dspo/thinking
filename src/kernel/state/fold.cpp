#include "kernel/state/fold.h"

#include <utility>

#include "kernel/commit/ops.h"
#include "kernel/state/apply.h"

namespace thinking::kernel {

std::expected<SessionState, Error> fold(const LogHeader &header,
                                        const std::vector<LogCommit> &commits) {
    (void)header;
    return fold(commits);
}

std::expected<SessionState, Error> fold(const std::vector<LogCommit> &commits) {
    SessionState empty;
    return foldFrom(empty, commits);
}

std::expected<SessionState, Error> foldFrom(const SessionState &initial,
                                            const std::vector<LogCommit> &commits) {
    SessionState state = initial;
    for (const auto &commit : commits) {
        if (commit.seq <= state.seq) continue;
        if (commit.seq != state.seq + 1) {
            return std::unexpected(Error{"log_corrupt", "non-contiguous commit seq"});
        }
        auto ops = parseOps(commit.ops);
        if (!ops) return std::unexpected(ops.error());
        auto applied = applyCommit(&state, commit.seq, *ops);
        if (!applied) return std::unexpected(applied.error());
    }
    return state;
}

}  // namespace thinking::kernel
