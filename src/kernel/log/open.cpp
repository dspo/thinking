#include "kernel/log/open.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/log/lock.h"
#include "kernel/log/reader.h"
#include "kernel/log/split.h"
#include "kernel/state/fold.h"

namespace thinking::kernel {

struct SessionFingerprint {
    struct Stamp {
        std::string name;
        std::uint64_t size = 0;
        std::int64_t mtime = 0;
        [[nodiscard]] bool operator==(const Stamp &other) const {
            return name == other.name && size == other.size && mtime == other.mtime;
        }
    };
    std::vector<Stamp> files;
    [[nodiscard]] bool operator==(const SessionFingerprint &other) const {
        return files == other.files;
    }
};

struct SessionStoreCache {
    struct Entry {
        SessionFingerprint fingerprint;
        LogHeader header;
        std::shared_ptr<SessionState> state;
        std::shared_ptr<std::vector<LogCommit>> commits;
        bool usedSnapshot = false;
        std::optional<std::uint64_t> snapshotSeq;
        std::uint64_t latestValidSnapshotSeq = 0;
        bool validSnapshotAtStateSeq = false;
        bool truncated = false;
        bool degraded = false;
    };
    std::mutex mutex;
    std::map<std::string, Entry> entries;
};

namespace {

struct LoadedState {
    SessionState state;
    bool usedSnapshot = false;
    std::optional<std::uint64_t> snapshotSeq;
    std::uint64_t latestValidSnapshotSeq = 0;
    bool validSnapshotAtStateSeq = false;
    bool degraded = false;
};

std::expected<LoadedState, Error> loadState(std::string_view sessionDir, const LogHeader &header,
                                            const std::vector<LogCommit> &commits,
                                            std::uint64_t baseSeq, bool allowDegraded) {
    const std::uint64_t tailSeq = commits.empty() ? baseSeq : commits.back().seq;
    auto snapshotSeqs = listSnapshotSeqs(sessionDir);
    std::ranges::reverse(snapshotSeqs);
    LoadedState loaded;
    for (const std::uint64_t seq : snapshotSeqs) {
        if (seq > tailSeq) continue;
        auto snapshot = readSnapshotFile(sessionDir, header, seq);
        if (!snapshot) continue;
        auto entries = split::loadEntries(sessionDir, seq);
        if (!entries) return std::unexpected(entries.error());
        if (entriesStateHash(*entries) != snapshot->entriesHash) continue;
        SessionState initial = snapshot->state;
        initial.entries = std::move(entries->entries);
        initial.entryOrder = std::move(entries->entryOrder);
        initial.head = std::move(entries->head);
        initial.seq = seq;
        auto folded = foldFrom(initial, commits);
        if (!folded) return std::unexpected(folded.error());
        loaded.state = std::move(*folded);
        loaded.usedSnapshot = true;
        loaded.snapshotSeq = seq;
        loaded.latestValidSnapshotSeq = seq;
        loaded.validSnapshotAtStateSeq = (loaded.state.seq == seq);
        return loaded;
    }
    if (baseSeq > 0) {
        if (!allowDegraded) {
            return std::unexpected(Error{"log_corrupt", "no valid snapshot for reclaimed log"});
        }
        const std::filesystem::path entriesPath = std::filesystem::path(sessionDir) / "entries.log";
        std::error_code existsEc;
        if (!std::filesystem::is_regular_file(entriesPath, existsEc)) {
            return std::unexpected(
                Error{"log_corrupt", "no valid snapshot and entries.log missing"});
        }
        auto entries = split::loadEntries(sessionDir, tailSeq);
        if (!entries) return std::unexpected(entries.error());
        entries->seq = tailSeq;
        loaded.state = std::move(*entries);
        loaded.degraded = true;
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
        if (!name.starts_with("commits-") || !name.ends_with(".log")) continue;
        std::error_code sizeEc;
        const auto size = entry.file_size(sizeEc);
        if (!sizeEc) total += size;
    }
    return total;
}

std::expected<bool, Error> maybeWriteSnapshot(std::string_view sessionDir, const LogHeader &header,
                                              const SessionState &state,
                                              std::uint64_t latestValidSnapshotSeq,
                                              bool validSnapshotAtStateSeq,
                                              const SnapshotConfig &config,
                                              std::set<std::string> *referencedBlobs) {
    if (state.seq == 0 || validSnapshotAtStateSeq) {
        cleanupSnapshots(sessionDir, config.keep);
        return false;
    }
    const bool intervalDue = config.intervalCommits > 0 &&
                             (latestValidSnapshotSeq == 0
                                  ? state.seq >= config.intervalCommits
                                  : state.seq >= latestValidSnapshotSeq + config.intervalCommits);
    // checkpoint 之后旧日志已回收，bytesThreshold 衡量当前活跃日志大小。
    const bool bytesDue =
        config.bytesThreshold > 0 && totalLogBytes(sessionDir) >= config.bytesThreshold;
    bool written = false;
    if (intervalDue || bytesDue) {
        auto write = writeSnapshotFile(sessionDir, header, state, referencedBlobs);
        if (!write) return std::unexpected(write.error());
        written = true;
    }
    cleanupSnapshots(sessionDir, config.keep);
    return written;
}

std::expected<void, Error> compactLogsAfterCheckpoint(
    std::string_view sessionDir, LogWriter &writer, std::uint64_t baseSeq,
    const SessionState &state, const std::set<std::string> *referencedBlobs) {
    auto base = writeBaseSeq(sessionDir, baseSeq);
    if (!base) return std::unexpected(base.error());
    auto reset = writer.resetForBase(baseSeq, state);
    if (!reset) return std::unexpected(reset.error());
    if (referencedBlobs != nullptr) {
        const BlobStore reader(std::string(sessionDir), false);
        std::set<std::string> keep = *referencedBlobs;
        const auto recordRefs = split::collectRecordRefs(sessionDir, reader);
        keep.insert(recordRefs.begin(), recordRefs.end());
        // 配置保留多份 snapshot 时，旧 snapshot 可能引用当前状态已不用的 blob；GC 需保留其引用。
        for (const std::uint64_t seq : listSnapshotSeqs(sessionDir)) {
            auto text =
                readWholeFile((std::filesystem::path(sessionDir) / snapshotFileName(seq)).string());
            if (!text) continue;
            auto parsed = parseJson(*text);
            const Json *stateWire = parsed ? parsed->find("state") : nullptr;
            if (stateWire == nullptr) continue;
            const auto refs = reader.collectRefs(*stateWire);
            keep.insert(refs.begin(), refs.end());
        }
        auto gc = BlobStore(std::string(sessionDir), true).garbageCollect(keep);
        if (!gc) return std::unexpected(gc.error());
    }
    return {};
}

bool validSessionId(std::string_view sessionId) {
    if (sessionId.empty() || sessionId == "." || sessionId == "..") return false;
    return std::ranges::none_of(sessionId, [](char c) { return c == '/' || c == '\\'; });
}

std::optional<SessionFingerprint> fingerprintSessionDir(std::string_view sessionDir) {
    std::error_code ec;
    SessionFingerprint result;
    const std::filesystem::path dir(sessionDir);
    std::filesystem::recursive_directory_iterator it(dir, ec);
    if (ec) return std::nullopt;
    for (const auto &entry : it) {
        if (entry.is_directory(ec)) continue;
        const std::string relative =
            std::filesystem::relative(entry.path(), dir, ec).generic_string();
        const std::string name = entry.path().filename().string();
        if (ec || relative.starts_with("blobs/")) continue;
        const bool relevant = name == "header.json" || name == "base.json" ||
                              name == "entries.log" || name == "tasks.log" || name == "misc.log" ||
                              (name.starts_with("commits-") && name.ends_with(".log")) ||
                              (name.starts_with("snap-") && name.ends_with(".snap")) ||
                              relative.starts_with("docs/") || relative.starts_with("journals/");
        if (!relevant) continue;
        std::error_code statEc;
        const auto size = entry.file_size(statEc);
        if (statEc) return std::nullopt;
        const auto mtime = entry.last_write_time(statEc);
        if (statEc) return std::nullopt;
        result.files.push_back(
            SessionFingerprint::Stamp{relative, static_cast<std::uint64_t>(size),
                                      static_cast<std::int64_t>(mtime.time_since_epoch().count())});
    }
    if (ec) return std::nullopt;
    std::ranges::sort(result.files, [](const auto &a, const auto &b) { return a.name < b.name; });
    return result;
}
void rememberCacheEntry(const std::shared_ptr<SessionStoreCache> &cache, const std::string &key,
                        SessionStoreCache::Entry entry) {
    if (!cache) return;
    std::scoped_lock lock(cache->mutex);
    constexpr std::size_t kMaxEntries = 16;
    if (cache->entries.size() >= kMaxEntries && !cache->entries.contains(key)) {
        cache->entries.erase(cache->entries.begin());
    }
    cache->entries.insert_or_assign(key, std::move(entry));
}

}  // namespace

Session::~Session() {
    if (m_readOnly || !m_builder || m_sessionDir.empty()) return;
    auto cache = m_cache.lock();
    if (!cache) return;
    // 发布期间仍持有 write.lock；mtime/size 在 appendCommit 的 fsync 后已可见，
    // 先 publish 再随成员析构释放锁，避免关闭句柄后到发布前被外部写入插入。
    auto fingerprint = fingerprintSessionDir(m_sessionDir);
    if (!fingerprint) return;
    SessionStoreCache::Entry entry;
    entry.fingerprint = std::move(*fingerprint);
    entry.header = m_header;
    entry.state = std::make_shared<SessionState>(m_builder->state());
    entry.commits = m_commits ? m_commits : std::make_shared<std::vector<LogCommit>>();
    entry.usedSnapshot = m_usedSnapshot;
    entry.snapshotSeq = m_snapshotSeq;
    entry.latestValidSnapshotSeq = m_latestValidSnapshotSeq;
    entry.validSnapshotAtStateSeq = m_validSnapshotAtStateSeq;
    entry.truncated = m_truncated;
    rememberCacheEntry(cache, m_sessionDir, std::move(entry));
}

Session::Session(Session &&) noexcept = default;
Session &Session::operator=(Session &&) noexcept = default;

const SessionState &Session::state() const {
    if (m_builder) return m_builder->state();
    return *m_readState;
}

SessionState &Session::mutableState() {
    if (m_builder) return m_builder->mutableState();
    return *m_readState;
}

std::expected<CommitInfo, Error> Session::commit(std::vector<Op> ops, CommitOptions opts) {
    if (m_readOnly || !m_builder) {
        return std::unexpected(Error{"read_only", "session opened read-only"});
    }
    auto result = m_builder->commit(std::move(ops), opts);
    if (!result) return std::unexpected(result.error());
    if (m_commits) m_commits->push_back(m_builder->lastCommit());
    return result;
}

std::expected<Session, Error> Session::openReadOnly(std::string_view sessionDir, LogConfig config,
                                                    bool allowDegraded) {
    auto reader = LogReader::openReadOnly(sessionDir, config);
    if (!reader) return std::unexpected(reader.error());
    auto loaded = loadState(sessionDir, reader->header(), reader->commits(), reader->baseSeq(),
                            allowDegraded);
    if (!loaded) return std::unexpected(loaded.error());
    Session session;
    session.m_sessionDir = std::string(sessionDir);
    session.m_header = reader->header();
    session.m_commits = std::make_shared<std::vector<LogCommit>>(reader->commits());
    session.m_usedSnapshot = loaded->usedSnapshot;
    session.m_snapshotSeq = loaded->snapshotSeq;
    session.m_latestValidSnapshotSeq = loaded->latestValidSnapshotSeq;
    session.m_validSnapshotAtStateSeq = loaded->validSnapshotAtStateSeq;
    session.m_truncated = reader->truncated();
    session.m_readOnly = true;
    session.m_degraded = loaded->degraded;
    session.m_readState = std::make_shared<SessionState>(std::move(loaded->state));
    return session;
}

std::expected<Session, Error> Session::openWritable(std::string_view sessionDir, LogConfig config,
                                                    SnapshotConfig snapshotConfig,
                                                    DocCatalog docs) {
    auto writer = LogWriter::open(sessionDir, config);
    if (!writer) return std::unexpected(writer.error());
    const LogHeader header = (*writer)->header();
    auto loaded =
        loadState(sessionDir, header, (*writer)->existingCommits(), (*writer)->baseSeq(), false);
    if (!loaded) return std::unexpected(loaded.error());
    const std::uint64_t stateSeq = loaded->state.seq;
    std::set<std::string> referencedBlobs;
    auto snap =
        maybeWriteSnapshot(sessionDir, header, loaded->state, loaded->latestValidSnapshotSeq,
                           loaded->validSnapshotAtStateSeq, snapshotConfig, &referencedBlobs);
    if (!snap) return std::unexpected(snap.error());
    const bool wroteSnapshot = *snap;
    auto commits = std::make_shared<std::vector<LogCommit>>((*writer)->existingCommits());
    const bool recoverBase =
        loaded->usedSnapshot && loaded->validSnapshotAtStateSeq && (*writer)->baseSeq() < stateSeq;
    if (wroteSnapshot || recoverBase) {
        auto compact = compactLogsAfterCheckpoint(sessionDir, **writer, stateSeq, loaded->state,
                                                  wroteSnapshot ? &referencedBlobs : nullptr);
        if (!compact) return std::unexpected(compact.error());
    }

    Session session;
    session.m_sessionDir = std::string(sessionDir);
    session.m_header = header;
    session.m_commits = std::move(commits);
    session.m_usedSnapshot = loaded->usedSnapshot || wroteSnapshot;
    session.m_snapshotSeq =
        wroteSnapshot ? std::optional<std::uint64_t>(stateSeq) : loaded->snapshotSeq;
    session.m_latestValidSnapshotSeq = wroteSnapshot ? stateSeq : loaded->latestValidSnapshotSeq;
    session.m_validSnapshotAtStateSeq = wroteSnapshot || loaded->validSnapshotAtStateSeq;
    session.m_truncated = (*writer)->wasTruncated();
    session.m_readOnly = false;
    session.m_writer = std::move(*writer);
    session.m_builder = std::make_unique<CommitBuilder>(*session.m_writer, std::move(loaded->state),
                                                        ClockFn{}, std::move(docs));
    return session;
}

SessionStore::SessionStore(std::string sessionsRoot)
    : m_root(std::move(sessionsRoot)), m_cache(std::make_shared<SessionStoreCache>()) {}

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
                                                         LogConfig config,
                                                         bool allowDegraded) const {
    if (!validSessionId(sessionId)) {
        return std::unexpected(Error{"invalid_session_id", "invalid session id"});
    }
    const std::string dir = sessionPath(sessionId);
    const auto beforeFingerprint = fingerprintSessionDir(dir);
    if (beforeFingerprint) {
        std::scoped_lock lock(m_cache->mutex);
        const auto it = m_cache->entries.find(dir);
        if (it != m_cache->entries.end() && it->second.fingerprint == *beforeFingerprint &&
            it->second.state && it->second.commits && (!it->second.degraded || allowDegraded)) {
            Session session;
            session.m_sessionDir = dir;
            session.m_header = it->second.header;
            session.m_commits = it->second.commits;
            session.m_usedSnapshot = it->second.usedSnapshot;
            session.m_snapshotSeq = it->second.snapshotSeq;
            session.m_latestValidSnapshotSeq = it->second.latestValidSnapshotSeq;
            session.m_validSnapshotAtStateSeq = it->second.validSnapshotAtStateSeq;
            session.m_truncated = it->second.truncated;
            session.m_readOnly = true;
            session.m_degraded = it->second.degraded;
            session.m_readState = it->second.state;
            session.m_cache = m_cache;
            return session;
        }
    }
    auto loaded = Session::openReadOnly(dir, config, allowDegraded);
    if (!loaded) return std::unexpected(loaded.error());
    loaded->m_cache = m_cache;
    // 仅当整个读取期间文件指纹未变化才入缓存；否则可能把旧状态绑定到新指纹上。
    const auto afterFingerprint = fingerprintSessionDir(dir);
    if (beforeFingerprint && afterFingerprint && *beforeFingerprint == *afterFingerprint) {
        SessionStoreCache::Entry entry;
        entry.fingerprint = *afterFingerprint;
        entry.header = loaded->m_header;
        entry.state = loaded->m_readState;
        entry.commits = loaded->m_commits;
        entry.usedSnapshot = loaded->m_usedSnapshot;
        entry.snapshotSeq = loaded->m_snapshotSeq;
        entry.latestValidSnapshotSeq = loaded->m_latestValidSnapshotSeq;
        entry.validSnapshotAtStateSeq = loaded->m_validSnapshotAtStateSeq;
        entry.truncated = loaded->m_truncated;
        entry.degraded = loaded->m_degraded;
        rememberCacheEntry(m_cache, dir, std::move(entry));
    }
    return loaded;
}

void SessionStore::setDocCatalog(DocCatalog docs) {
    std::scoped_lock lock(m_docMutex);
    m_docs = std::move(docs);
}

DocCatalog SessionStore::docCatalog() const {
    std::scoped_lock lock(m_docMutex);
    return m_docs;
}

std::expected<Session, Error> SessionStore::openWritable(std::string_view sessionId,
                                                         LogConfig config,
                                                         SnapshotConfig snapshotConfig) const {
    if (!validSessionId(sessionId)) {
        return std::unexpected(Error{"invalid_session_id", "invalid session id"});
    }
    const std::string dir = sessionPath(sessionId);
    const DocCatalog docs = docCatalog();
    auto diskHeader = readHeader(dir);
    if (diskHeader && diskHeader->format == kLogFormat) {
        auto lock = WriteLock::acquire(dir);
        if (!lock) return std::unexpected(lock.error());
        auto fingerprint = fingerprintSessionDir(dir);
        if (fingerprint) {
            std::optional<SessionStoreCache::Entry> cached;
            {
                std::scoped_lock cacheLock(m_cache->mutex);
                const auto it = m_cache->entries.find(dir);
                if (it != m_cache->entries.end() && it->second.fingerprint == *fingerprint &&
                    it->second.state && it->second.commits && !it->second.degraded) {
                    cached = it->second;
                }
            }
            if (cached) {
                const std::uint64_t stateSeq = cached->state->seq;
                std::set<std::string> referencedBlobs;
                auto snap = maybeWriteSnapshot(
                    dir, *diskHeader, *cached->state, cached->latestValidSnapshotSeq,
                    cached->validSnapshotAtStateSeq, snapshotConfig, &referencedBlobs);
                if (!snap) return std::unexpected(snap.error());
                const bool wroteSnapshot = *snap;
                auto segmentIndex = split::maxSegmentIndex(dir);
                if (!segmentIndex) return std::unexpected(segmentIndex.error());
                auto base = readBaseSeq(dir);
                if (!base) return std::unexpected(base.error());

                auto writer = std::make_unique<LogWriter>();
                writer->m_config = config;
                writer->m_sessionDir = dir;
                writer->m_blobs = BlobStore(dir, true);
                writer->m_header = *diskHeader;
                writer->m_existing = cached->commits;
                writer->m_lock = std::move(*lock);
                writer->m_baseSeq = base->value_or(0);
                writer->m_segmentIndex = *segmentIndex == 0 ? 1 : *segmentIndex;
                writer->m_truncated = cached->truncated;
                const bool recoverBase = cached->usedSnapshot && cached->validSnapshotAtStateSeq &&
                                         writer->m_baseSeq < stateSeq;
                if (wroteSnapshot || recoverBase) {
                    auto compact =
                        compactLogsAfterCheckpoint(dir, *writer, stateSeq, *cached->state,
                                                   wroteSnapshot ? &referencedBlobs : nullptr);
                    if (!compact) return std::unexpected(compact.error());
                    writer->m_truncated = false;
                } else {
                    auto segment = writer->openSegment(writer->m_segmentIndex);
                    if (!segment) return std::unexpected(segment.error());
                }

                Session session;
                session.m_sessionDir = dir;
                session.m_header = *diskHeader;
                session.m_commits = cached->commits;
                session.m_usedSnapshot = cached->usedSnapshot || wroteSnapshot;
                session.m_snapshotSeq =
                    wroteSnapshot ? std::optional<std::uint64_t>(stateSeq) : cached->snapshotSeq;
                session.m_latestValidSnapshotSeq =
                    wroteSnapshot ? stateSeq : cached->latestValidSnapshotSeq;
                session.m_validSnapshotAtStateSeq =
                    wroteSnapshot || cached->validSnapshotAtStateSeq;
                session.m_truncated = writer->m_truncated;
                session.m_readOnly = false;
                session.m_writer = std::move(writer);
                session.m_builder = std::make_unique<CommitBuilder>(
                    *session.m_writer, *cached->state, ClockFn{}, docs);
                session.m_cache = m_cache;
                return session;
            }
        }
        // 未命中缓存：释放临时锁，走完整校验/加载路径。
        lock->reset();
    }
    auto loaded = Session::openWritable(dir, config, snapshotConfig, docs);
    if (!loaded) return std::unexpected(loaded.error());
    loaded->m_cache = m_cache;
    return loaded;
}

}  // namespace thinking::kernel
