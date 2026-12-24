#include "kernel/commit/builder.h"

#include <chrono>
#include <utility>

#include "kernel/common/chaos.h"
#include "kernel/log/format.h"
#include "kernel/state/apply.h"

namespace thinking::kernel {

std::int64_t systemNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

CommitBuilder::CommitBuilder(LogWriter &writer, SessionState initial, ClockFn clock,
                             DocCatalog docs)
    : m_writer(writer),
      m_state(std::move(initial)),
      m_clock(std::move(clock)),
      m_docs(std::move(docs)) {}

std::expected<CommitInfo, Error> CommitBuilder::commit(std::vector<Op> ops, CommitOptions opts) {
    std::scoped_lock lock(m_mutex);
    auto normalized = parseOps(opsToJson(ops));
    if (!normalized) return std::unexpected(normalized.error());
    const std::uint64_t seq = m_state.seq + 1;
    SessionState scratch = m_state;
    auto applied = applyCommit(&scratch, seq, *normalized);
    if (!applied) return std::unexpected(applied.error());
    const std::int64_t ts = opts.ts.value_or(m_clock ? m_clock() : systemNowMs());
    Json normalizedOps = opsToJson(*normalized);
    std::vector<Op> storageOps = *normalized;
    for (auto &storageOp : storageOps) {
        if (!std::holds_alternative<DocOp>(storageOp)) continue;
        const DocOp &doc = std::get<DocOp>(storageOp);
        if (m_docs.encodingOf(doc.name) != DocEncoding::Delta) continue;
        const auto oldIt = m_state.docs.find(doc.name);
        if (oldIt == m_state.docs.end() || oldIt->second.v != doc.v) continue;
        storageOp = DocPatchOp{doc.name, doc.v, diffDocPatch(oldIt->second.value, doc.value)};
    }
    auto line = encodeCommitLine(seq, ts, opsToJson(storageOps), m_writer.blobs());
    if (!line) return std::unexpected(line.error());
    chaosPoint("before_commit");
    auto appended = m_writer.appendCommit(*line);
    if (!appended) return std::unexpected(appended.error());
    chaosPoint("after_commit");
    m_state = std::move(scratch);
    m_lastCommit = LogCommit{seq, ts, std::move(normalizedOps), {}};
    return *applied;
}

}  // namespace thinking::kernel
