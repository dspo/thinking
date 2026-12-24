#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <set>
#include <string>
#include <string_view>

#include "kernel/common/error.h"
#include "kernel/common/json.h"

namespace thinking::kernel {

// 大于阈值的字符串，以及序列化后超过阈值的容器，外置为内容寻址 blob，
// 日志/快照/状态中只保留 {"$blob":<hash>,"$size":<n>} 引用。
inline constexpr std::size_t kBlobStringThreshold = 1024;
inline constexpr std::size_t kBlobContainerThreshold = 4096;

class BlobStore {
public:
    BlobStore() = default;
    BlobStore(std::string sessionDir, bool writable);

    [[nodiscard]] bool writable() const { return m_writable; }
    [[nodiscard]] const std::string &sessionDir() const { return m_sessionDir; }

    [[nodiscard]] std::expected<Json, Error> encode(const Json &value) const;
    [[nodiscard]] std::expected<Json, Error> decode(const Json &value) const;

    [[nodiscard]] static bool isRef(const Json &value);
    [[nodiscard]] std::set<std::string> collectRefs(const Json &wireValue) const;
    [[nodiscard]] std::expected<void, Error> garbageCollect(
        const std::set<std::string> &referenced) const;

private:
    struct Encoded {
        Json value;
        std::size_t size = 0;
    };

    [[nodiscard]] std::expected<Encoded, Error> encodeNode(const Json &value,
                                                           bool allowContainer) const;
    [[nodiscard]] std::expected<Json, Error> writeBlob(const Json &original,
                                                       std::size_t size) const;
    [[nodiscard]] std::expected<Json, Error> readBlob(std::string_view hash) const;
    [[nodiscard]] std::string blobPath(std::string_view hash) const;

    std::string m_sessionDir;
    bool m_writable = false;
};

}  // namespace thinking::kernel
