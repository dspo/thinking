#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/log/format.h"
#include "kernel/log/lock.h"

namespace thinking::kernel {

struct SessionState;

// 单写者日志追加器：线程间串行化 + group commit（并发提交合并为一次 write + fsync）。
class LogWriter {
public:
    LogWriter() = default;
    ~LogWriter();
    LogWriter(const LogWriter &) = delete;
    LogWriter &operator=(const LogWriter &) = delete;
    LogWriter(LogWriter &&) = delete;
    LogWriter &operator=(LogWriter &&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<LogWriter>, Error> open(
        std::string_view sessionDir, LogConfig config = {});

    // 传入单行 canonical JSON（可不带换行），落盘并 fsync 后返回。
    [[nodiscard]] std::expected<void, Error> appendCommit(std::string_view line);

    [[nodiscard]] std::expected<void, Error> sync();
    void close();

    [[nodiscard]] const LogHeader &header() const { return m_header; }
    [[nodiscard]] const std::vector<LogCommit> &existingCommits() const { return *m_existing; }
    [[nodiscard]] std::uint64_t lastSeq() const;
    [[nodiscard]] std::uint64_t baseSeq() const { return m_baseSeq; }
    // checkpoint 在 tail 落盘后调用：清空旧日志段并从 baseSeq+1 继续追加。
    [[nodiscard]] std::expected<void, Error> resetForBase(std::uint64_t baseSeq,
                                                          const SessionState &state);
    [[nodiscard]] std::uint64_t currentSegmentIndex() const { return m_segmentIndex; }
    [[nodiscard]] bool wasTruncated() const { return m_truncated; }
    [[nodiscard]] const BlobStore *blobs() const { return &m_blobs; }
    BlobStore &mutableBlobs() { return m_blobs; }

private:
    friend class SessionStore;

    struct Request {
        std::map<std::string, std::string> records;
        std::string marker;
        std::expected<void, Error> result;
        bool done = false;
    };

    [[nodiscard]] static std::expected<std::unique_ptr<LogWriter>, Error> openInternal(
        std::string_view sessionDir, LogConfig config);
    [[nodiscard]] std::expected<void, Error> openSegment(std::uint64_t index);
    [[nodiscard]] std::expected<void, Error> rollSegment();
    [[nodiscard]] std::expected<void, Error> writeBatch(
        const std::vector<std::shared_ptr<Request>> &batch);

    LogConfig m_config;
    std::string m_sessionDir;
    LogHeader m_header;
    std::shared_ptr<std::vector<LogCommit>> m_existing = std::make_shared<std::vector<LogCommit>>();
    std::unique_ptr<WriteLock> m_lock;
    std::uint64_t m_segmentIndex = 0;
    std::uint64_t m_currentSize = 0;
    int m_fd = -1;
    bool m_closed = false;
    bool m_truncated = false;
    std::uint64_t m_baseSeq = 0;
    BlobStore m_blobs;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::shared_ptr<Request>> m_pending;
    bool m_flushing = false;
};

}  // namespace thinking::kernel
