#pragma once

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "kernel/log/blob.h"
#include "kernel/state/state.h"

namespace thinking::kernel::split {

struct Marker {
    std::uint64_t seq = 0;
    std::int64_t ts = 0;
    std::string crc;
    Json descriptors = Json::array();
};

struct RecordKey {
    char kind = 'm';
    std::uint64_t seq = 0;
    std::uint64_t index = 0;

    bool operator<(const RecordKey &other) const {
        if (kind != other.kind) return kind < other.kind;
        if (seq != other.seq) return seq < other.seq;
        return index < other.index;
    }
};

struct LoadedRecords {
    std::map<RecordKey, Json> ops;
};

[[nodiscard]] std::string commitsPattern();
[[nodiscard]] bool isMarkerFileName(std::string_view name);
[[nodiscard]] std::expected<std::string, Error> appendOps(std::string_view sessionDir,
                                                          std::uint64_t seq, const Json &wireOps,
                                                          Json *descriptorsOut);
[[nodiscard]] std::expected<std::string, Error> encodeMarker(std::uint64_t seq, std::int64_t ts,
                                                             std::string_view crc,
                                                             const Json &descriptors);
[[nodiscard]] std::expected<Marker, Error> parseMarker(std::string_view line);
[[nodiscard]] std::expected<LoadedRecords, Error> loadRecords(std::string_view sessionDir,
                                                              std::uint64_t baseSeq);
// 收集所有保留下来的分类记录中引用的 blob（用于 GC 不误删 rewindable 历史/旧记录引用的值）。
[[nodiscard]] std::set<std::string> collectRecordRefs(std::string_view sessionDir,
                                                      const BlobStore &blobs);
// 可写打开前修复：截断各记录文件尾部未写完的残行（无换行结尾或非法 JSON 残行）。
[[nodiscard]] std::expected<void, Error> repairRecordFiles(std::string_view sessionDir);
// 丢弃 seq > cutoffSeq 的未提交记录（尾部撕裂/崩溃遗留），保持下一次同 seq 追加无歧义。
[[nodiscard]] std::expected<void, Error> pruneRecordsAfter(std::string_view sessionDir,
                                                           std::uint64_t cutoffSeq);

[[nodiscard]] std::expected<void, Error> resetCheckpoint(std::string_view sessionDir,
                                                         std::uint64_t baseSeq,
                                                         const SessionState &state);

}  // namespace thinking::kernel::split
