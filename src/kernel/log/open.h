#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/commit/builder.h"
#include "kernel/common/error.h"
#include "kernel/log/format.h"
#include "kernel/log/snapshot.h"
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
                                                                    LogConfig config = {});
    [[nodiscard]] static std::expected<Session, Error> openWritable(
        std::string_view sessionDir, LogConfig config = {}, SnapshotConfig snapshotConfig = {});

    [[nodiscard]] const LogHeader &header() const { return m_header; }
    [[nodiscard]] const SessionState &state() const;
    [[nodiscard]] SessionState &mutableState();
    [[nodiscard]] const std::vector<LogCommit> &commits() const { return *m_commits; }
    [[nodiscard]] bool usedSnapshot() const { return m_usedSnapshot; }
    [[nodiscard]] std::optional<std::uint64_t> snapshotSeq() const { return m_snapshotSeq; }
    [[nodiscard]] bool truncated() const { return m_truncated; }
    [[nodiscard]] bool readOnly() const { return m_readOnly; }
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
    [[nodiscard]] std::expected<Session, Error> openReadOnly(std::string_view sessionId,
                                                             LogConfig config = {}) const;
    [[nodiscard]] std::expected<Session, Error> openWritable(
        std::string_view sessionId, LogConfig config = {},
        SnapshotConfig snapshotConfig = {}) const;

private:
    std::string m_root;
    std::shared_ptr<SessionStoreCache> m_cache;
};

}  // namespace thinking::kernel
