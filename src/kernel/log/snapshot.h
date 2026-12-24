#pragma once

#include <cstdint>
#include <expected>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/log/blob.h"
#include "kernel/log/format.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

struct SnapshotConfig {
    std::uint64_t intervalCommits = 256;
    std::uint64_t bytesThreshold = 8U << 20U;
    std::size_t keep = 1;
};

struct SnapshotData {
    std::uint64_t seq = 0;
    std::string stateHash;
    std::string entriesHash;
    // 只含可变状态（docs/tasks/effects/signals/recipes/counters）。
    SessionState state;
};

[[nodiscard]] std::string snapshotFileName(std::uint64_t seq);

[[nodiscard]] std::expected<std::string, Error> encodeSnapshot(const LogHeader &header,
                                                               const SessionState &state,
                                                               const BlobStore *blobs = nullptr);
[[nodiscard]] std::expected<void, Error> writeSnapshotFile(
    std::string_view sessionDir, const LogHeader &header, const SessionState &state,
    std::set<std::string> *referencedBlobs = nullptr);
[[nodiscard]] std::expected<SnapshotData, Error> decodeSnapshot(const LogHeader &header,
                                                                std::string_view text,
                                                                const BlobStore *blobs = nullptr);
[[nodiscard]] std::expected<SnapshotData, Error> readSnapshotFile(std::string_view sessionDir,
                                                                  const LogHeader &header,
                                                                  std::uint64_t seq);
[[nodiscard]] std::vector<std::uint64_t> listSnapshotSeqs(std::string_view sessionDir);
void cleanupSnapshots(std::string_view sessionDir, std::size_t keep);

}  // namespace thinking::kernel
