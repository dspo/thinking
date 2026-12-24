#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/commit/builder.h"
#include "kernel/common/error.h"
#include "kernel/log/format.h"
#include "kernel/log/snapshot.h"
#include "kernel/state/doc.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

struct SessionStoreCache;

class Session {
public:
    Session() = default;
    ~Session();
    Session(Session &&) noexcept;
    Session &operator=(Session &&) noexcept;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    [[nodiscard]] static std::expected<Session, Error> openReadOnly(std::string_view sessionDir,
                                                                    LogConfig config = {},
                                                                    bool allowDegraded = false);
    [[nodiscard]] static std::expected<Session, Error> openWritable(
        std::string_view sessionDir, LogConfig config = {}, SnapshotConfig snapshotConfig = {},
        DocCatalog docs = {});

    [[nodiscard]] const LogHeader &header() const { return m_header; }
    [[nodiscard]] const SessionState &state() const;
    [[nodiscard]] SessionState &mutableState();
    [[nodiscard]] const std::vector<LogCommit> &commits() const { return *m_commits; }
    [[nodiscard]] bool usedSnapshot() const { return m_usedSnapshot; }
    [[nodiscard]] std::optional<std::uint64_t> snapshotSeq() const { return m_snapshotSeq; }
    [[nodiscard]] bool truncated() const { return m_truncated; }
    [[nodiscard]] bool readOnly() const { return m_readOnly; }
    // 只读降级打开：快照无效且 baseSeq>0，仅从 entries.log 重建 transcript 供导出。
    [[nodiscard]] bool degraded() const { return m_degraded; }
    [[nodiscard]] LogWriter *writer() const { return m_writer.get(); }

    [[nodiscard]] std::expected<CommitInfo, Error> commit(std::vector<Op> ops,
                                                          CommitOptions opts = {});

private:
    friend class SessionStore;

    std::string m_sessionDir;
    LogHeader m_header;
    std::shared_ptr<std::vector<LogCommit>> m_commits;
    bool m_usedSnapshot = false;
    std::optional<std::uint64_t> m_snapshotSeq;
    std::uint64_t m_latestValidSnapshotSeq = 0;
    bool m_validSnapshotAtStateSeq = false;
    bool m_truncated = false;
    bool m_readOnly = true;
    bool m_degraded = false;
    std::shared_ptr<SessionState> m_readState;
    std::unique_ptr<LogWriter> m_writer;
    std::unique_ptr<CommitBuilder> m_builder;
    std::weak_ptr<SessionStoreCache> m_cache;
};

// 会话目录存储（根目录由宿主注入）：创建/打开/列举。
class SessionStore {
public:
    explicit SessionStore(std::string sessionsRoot);

    [[nodiscard]] std::string sessionPath(std::string_view sessionId) const;
    [[nodiscard]] std::expected<std::vector<std::string>, Error> listSessions() const;
    [[nodiscard]] std::expected<void, Error> createSession(std::string_view sessionId,
                                                           std::int64_t createdAt) const;
    // allowDegraded：仅显式导出 transcript 路径启用；快照无效且 baseSeq>0 时仅从 entries.log
    // 重建 entries（state 不含 docs/tasks/effects，Session::degraded()==true）。
    [[nodiscard]] std::expected<Session, Error> openReadOnly(std::string_view sessionId,
                                                             LogConfig config = {},
                                                             bool allowDegraded = false) const;
    [[nodiscard]] std::expected<Session, Error> openWritable(
        std::string_view sessionId, LogConfig config = {},
        SnapshotConfig snapshotConfig = {}) const;
    // 扩展注册后声明其私有文档的持久化编码；此后打开的会话按声明编码。
    void setDocCatalog(DocCatalog docs);

private:
    [[nodiscard]] DocCatalog docCatalog() const;

    std::string m_root;
    std::shared_ptr<SessionStoreCache> m_cache;
    mutable std::mutex m_docMutex;
    DocCatalog m_docs;
};

}  // namespace thinking::kernel
