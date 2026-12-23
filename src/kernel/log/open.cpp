#include "kernel/log/open.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <utility>

#include "kernel/common/io.h"
#include "kernel/log/migrator.h"
#include "kernel/log/reader.h"
#include "kernel/state/fold.h"

namespace thinking::kernel {

namespace {

struct LoadedState {
    SessionState state;
    bool usedSnapshot = false;
    std::optional<std::uint64_t> snapshotSeq;
    std::uint64_t latestValidSnapshotSeq = 0;
    bool validSnapshotAtStateSeq = false;
};

std::expected<LoadedState, Error> loadState(std::string_view sessionDir, const LogHeader &header,
                                            const std::vector<LogCommit> &commits) {
    const std::uint64_t tailSeq = commits.empty() ? 0 : commits.back().seq;
    auto snapshotSeqs = listSnapshotSeqs(sessionDir);
    std::ranges::reverse(snapshotSeqs);
    LoadedState loaded;
    for (const std::uint64_t seq : snapshotSeqs) {
        if (seq > tailSeq) continue;
        auto snapshot = readSnapshotFile(sessionDir, header, seq);
        if (!snapshot) continue;
        auto folded = foldFrom(snapshot->state, commits);
        if (!folded) return std::unexpected(folded.error());
        loaded.state = std::move(*folded);
        loaded.usedSnapshot = true;
        loaded.snapshotSeq = seq;
        loaded.latestValidSnapshotSeq = seq;
        loaded.validSnapshotAtStateSeq = (loaded.state.seq == seq);
        return loaded;
    }
    auto folded = fold(commits);
    if (!folded) return std::unexpected(folded.error());
    loaded.state = std::move(*folded);
    return loaded;
}

std::uint64_t totalLogBytes(std::string_view sessionDir) {
    std::uint64_t total = 0;
    std::error_code ec;
    for (const auto &entry :
         std::filesystem::directory_iterator(std::filesystem::path(sessionDir), ec)) {
        if (ec) break;
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("log-") || !name.ends_with(".seg")) continue;
        std::error_code sizeEc;
        const auto size = entry.file_size(sizeEc);
        if (!sizeEc) total += size;
    }
    return total;
}

std::expected<void, Error> maybeWriteSnapshot(std::string_view sessionDir, const LogHeader &header,
                                              const LoadedState &loaded,
                                              const SnapshotConfig &config) {
    if (loaded.state.seq == 0 || loaded.validSnapshotAtStateSeq) {
        cleanupSnapshots(sessionDir, config.keep);
        return {};
    }
    const bool intervalDue =
        config.intervalCommits > 0 &&
        (loaded.latestValidSnapshotSeq == 0
             ? loaded.state.seq >= config.intervalCommits
             : loaded.state.seq >= loaded.latestValidSnapshotSeq + config.intervalCommits);
    const bool bytesDue =
        config.bytesThreshold > 0 && totalLogBytes(sessionDir) >= config.bytesThreshold;
    if (intervalDue || bytesDue) {
        auto written = writeSnapshotFile(sessionDir, header, loaded.state);
        if (!written) return written;
    }
    cleanupSnapshots(sessionDir, config.keep);
    return {};
}

bool validSessionId(std::string_view sessionId) {
    if (sessionId.empty() || sessionId == "." || sessionId == "..") return false;
    return std::ranges::none_of(sessionId, [](char c) { return c == '/' || c == '\\'; });
}

}  // namespace

const SessionState &Session::state() const {
    if (m_builder) return m_builder->state();
    return m_readState;
}

SessionState &Session::mutableState() {
    if (m_builder) return m_builder->mutableState();
    return m_readState;
}

std::expected<CommitInfo, Error> Session::commit(std::vector<Op> ops, CommitOptions opts) {
    if (m_readOnly || !m_builder) {
        return std::unexpected(Error{"read_only", "session opened read-only"});
    }
    return m_builder->commit(std::move(ops), opts);
}

std::expected<Session, Error> Session::openReadOnly(std::string_view sessionDir, LogConfig config) {
    auto reader = LogReader::openReadOnly(sessionDir, config);
    if (!reader) return std::unexpected(reader.error());
    auto migrated = MigratorRegistry::instance().migrate(reader->header(), reader->commits());
    if (!migrated) return std::unexpected(migrated.error());
    auto loaded = loadState(sessionDir, migrated->header, migrated->commits);
    if (!loaded) return std::unexpected(loaded.error());
    Session session;
    session.m_sessionDir = std::string(sessionDir);
    session.m_header = migrated->header;
    session.m_commits = std::move(migrated->commits);
    session.m_usedSnapshot = loaded->usedSnapshot;
    session.m_snapshotSeq = loaded->snapshotSeq;
    session.m_truncated = reader->truncated();
    session.m_readOnly = true;
    session.m_readState = std::move(loaded->state);
    return session;
}

std::expected<Session, Error> Session::openWritable(std::string_view sessionDir, LogConfig config,
                                                    SnapshotConfig snapshotConfig) {
    auto writer = LogWriter::open(sessionDir, config);
    if (!writer) return std::unexpected(writer.error());
    auto migrated =
        MigratorRegistry::instance().migrate((*writer)->header(), (*writer)->existingCommits());
    if (!migrated) return std::unexpected(migrated.error());
    const LogHeader header = migrated->header;
    auto loaded = loadState(sessionDir, header, migrated->commits);
    if (!loaded) return std::unexpected(loaded.error());
    auto snap = maybeWriteSnapshot(sessionDir, header, *loaded, snapshotConfig);
    if (!snap) return std::unexpected(snap.error());

    Session session;
    session.m_sessionDir = std::string(sessionDir);
    session.m_header = header;
    session.m_commits = std::move(migrated->commits);
    session.m_usedSnapshot = loaded->usedSnapshot;
    session.m_snapshotSeq = loaded->snapshotSeq;
    session.m_truncated = (*writer)->wasTruncated();
    session.m_readOnly = false;
    session.m_writer = std::move(*writer);
    session.m_builder =
        std::make_unique<CommitBuilder>(*session.m_writer, std::move(loaded->state));
    return session;
}

SessionStore::SessionStore(std::string sessionsRoot) : m_root(std::move(sessionsRoot)) {}

std::string SessionStore::sessionPath(std::string_view sessionId) const {
    return (std::filesystem::path(m_root) / sessionId).string();
}

std::expected<std::vector<std::string>, Error> SessionStore::listSessions() const {
    std::vector<std::string> ids;
    std::error_code ec;
    if (!std::filesystem::exists(m_root, ec)) {
        if (ec) return std::unexpected(Error{"io_error", "stat sessions root: " + ec.message()});
        return ids;
    }
    if (!std::filesystem::is_directory(m_root, ec) || ec) {
        return std::unexpected(Error{"not_found", "sessions root is not a directory"});
    }
    for (const auto &entry : std::filesystem::directory_iterator(m_root, ec)) {
        if (ec) return std::unexpected(Error{"io_error", "list sessions root: " + ec.message()});
        if (!entry.is_directory(ec) || ec) continue;
        auto header = readHeader(entry.path().string());
        if (!header) continue;
        ids.push_back(header->sessionId);
    }
    std::ranges::sort(ids);
    return ids;
}

std::expected<void, Error> SessionStore::createSession(std::string_view sessionId,
                                                       std::int64_t createdAt) const {
    if (!validSessionId(sessionId)) {
        return std::unexpected(Error{"invalid_session_id", "invalid session id"});
    }
    const std::string dir = sessionPath(sessionId);
    std::error_code ec;
    if (std::filesystem::exists(dir, ec)) {
        return std::unexpected(Error{"already_exists", "session already exists"});
    }
    return createSessionDir(dir, LogHeader{1, std::string(sessionId), createdAt});
}

std::expected<Session, Error> SessionStore::openReadOnly(std::string_view sessionId,
                                                         LogConfig config) const {
    if (!validSessionId(sessionId)) {
        return std::unexpected(Error{"invalid_session_id", "invalid session id"});
    }
    return Session::openReadOnly(sessionPath(sessionId), config);
}

std::expected<Session, Error> SessionStore::openWritable(std::string_view sessionId,
                                                         LogConfig config,
                                                         SnapshotConfig snapshotConfig) const {
    if (!validSessionId(sessionId)) {
        return std::unexpected(Error{"invalid_session_id", "invalid session id"});
    }
    return Session::openWritable(sessionPath(sessionId), config, snapshotConfig);
}

}  // namespace thinking::kernel
