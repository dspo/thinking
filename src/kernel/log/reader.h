#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/log/blob.h"
#include "kernel/log/format.h"
#include "kernel/log/lock.h"

namespace thinking::kernel {

// 只读日志读取器：按段顺序扫描并校验 crc/seq；遇首个无效行即止（绝不写盘）。
class LogReader {
public:
    [[nodiscard]] static std::expected<LogReader, Error> openReadOnly(std::string_view sessionDir,
                                                                      LogConfig config = {});

    // 可写打开校验：获取 write.lock；尾部撕裂截断到最后有效提交；中间损坏 log_corrupt。
    [[nodiscard]] static std::expected<LogReader, Error> openWritable(std::string_view sessionDir,
                                                                      LogConfig config = {});

    [[nodiscard]] const LogHeader &header() const { return m_header; }
    [[nodiscard]] const std::vector<LogCommit> &commits() const { return m_commits; }
    std::vector<LogCommit> takeCommits() { return std::move(m_commits); }
    [[nodiscard]] std::uint64_t baseSeq() const { return m_baseSeq; }
    [[nodiscard]] std::uint64_t tailSeq() const {
        return m_commits.empty() ? m_baseSeq : m_commits.back().seq;
    }
    [[nodiscard]] bool truncated() const { return m_truncated; }
    [[nodiscard]] bool corruptTail() const { return m_corruptTail; }
    [[nodiscard]] std::unique_ptr<WriteLock> releaseLock() { return std::move(m_lock); }

private:
    [[nodiscard]] static std::expected<LogReader, Error> openImpl(std::string_view sessionDir,
                                                                  bool writable);

    LogHeader m_header;
    std::vector<LogCommit> m_commits;
    bool m_truncated = false;
    bool m_corruptTail = false;
    bool m_readOnly = true;
    std::uint64_t m_baseSeq = 0;
    std::unique_ptr<WriteLock> m_lock;
    BlobStore m_blobs;
};

}  // namespace thinking::kernel
