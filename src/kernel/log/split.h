#pragma once

#include <cstdint>
#include <expected>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>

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
// 扫 marker 段文件返回最大段号；目录为空返回 0，读目录失败返回 io_error。
[[nodiscard]] std::expected<std::uint64_t, Error> maxSegmentIndex(std::string_view sessionDir);
// 将 wireOps 按类别拆分为记录文件内容（不落盘）；返回路径 -> 追加内容。
[[nodiscard]] std::expected<std::map<std::string, std::string>, Error> prepareOps(
    std::string_view sessionDir, std::uint64_t seq, const Json &wireOps, Json *descriptorsOut);
// 追加写入记录文件；fsync=true 时每个受影响文件 flush 一次。
[[nodiscard]] std::expected<void, Error> writeRecords(
    const std::map<std::string, std::string> &byFile, bool fsync);
[[nodiscard]] std::expected<std::string, Error> encodeMarker(std::uint64_t seq, std::int64_t ts,
                                                             std::string_view crc,
                                                             const Json &descriptors);
[[nodiscard]] std::expected<Marker, Error> parseMarker(std::string_view line);
[[nodiscard]] std::expected<LoadedRecords, Error> loadRecords(std::string_view sessionDir,
                                                              std::uint64_t baseSeq);
// 从 append-only 的 entries.log 重建 seq <= maxSeq 的 entries/entryOrder/head。
[[nodiscard]] std::expected<SessionState, Error> loadEntries(std::string_view sessionDir,
                                                             std::uint64_t maxSeq);
// 收集所有保留下来的分类记录中引用的 blob（用于 GC 不误删仍被记录引用的值）。
[[nodiscard]] std::set<std::string> collectRecordRefs(std::string_view sessionDir,
                                                      const BlobStore &blobs);
// 可写打开前修复：截断各记录文件尾部未写完的残行（无换行结尾或非法 JSON 残行）。
[[nodiscard]] std::expected<void, Error> repairRecordFiles(std::string_view sessionDir);
// 丢弃 seq > cutoffSeq 的未提交记录（尾部撕裂/崩溃遗留），保持下一次同 seq 追加无歧义。
[[nodiscard]] std::expected<void, Error> pruneRecordsAfter(std::string_view sessionDir,
                                                           std::uint64_t cutoffSeq);

// checkpoint 回收：清空 tasks/misc/docs/journals 的旧 tail 记录；entries.log 仅追加不回收。
[[nodiscard]] std::expected<void, Error> resetCheckpoint(std::string_view sessionDir,
                                                         std::uint64_t baseSeq);

}  // namespace thinking::kernel::split
