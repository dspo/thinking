#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "kernel/log/blob.h"

namespace thinking::kernel {

inline constexpr int kLogFormat = 1;

struct LogHeader {
    int format = 1;
    std::string sessionId;
    std::int64_t createdAt = 0;
};

struct LogCommit {
    std::uint64_t seq = 0;
    std::int64_t ts = 0;
    Json ops = Json::array();
    std::string rawLine;
};

struct LogConfig {
    std::size_t segmentBytes = 64U << 20U;
    bool fsync = true;
};

[[nodiscard]] std::expected<LogHeader, Error> readHeader(std::string_view sessionDir);
[[nodiscard]] std::expected<std::optional<std::uint64_t>, Error> readBaseSeq(
    std::string_view sessionDir);
[[nodiscard]] std::expected<void, Error> writeBaseSeq(std::string_view sessionDir,
                                                      std::uint64_t seq);
[[nodiscard]] std::expected<void, Error> writeHeader(std::string_view sessionDir,
                                                     const LogHeader &header);
[[nodiscard]] std::expected<void, Error> createSessionDir(std::string_view sessionDir,
                                                          const LogHeader &header);

// 构造单行提交记录（不含换行）：crc = xxh3_64(canonical({"seq":..,"ts":..,"ops":..}))。
[[nodiscard]] std::expected<std::string, Error> encodeCommitLine(std::uint64_t seq, std::int64_t ts,
                                                                 const Json &ops,
                                                                 const BlobStore *blobs = nullptr);
[[nodiscard]] std::string segmentFileName(std::uint64_t index);

// 校验一条提交行；成功返回解析结果。
[[nodiscard]] std::expected<LogCommit, Error> decodeCommitLine(std::string_view line,
                                                               const BlobStore *blobs = nullptr);

}  // namespace thinking::kernel
