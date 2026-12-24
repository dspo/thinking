#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "runtime/effect/provider.h"

namespace thinking::runtime {

// 同一 Host 生命周期内复用 granted.read 结果；以 size + mtime 校验磁盘版本，
// granted.write 后使对应条目失效。避免每个 task phase 重复读目录缓存/配置文件。
class GrantedReadCache {
public:
    struct Entry {
        std::uint64_t size = 0;
        std::int64_t mtime = 0;
        std::string content;
    };

    [[nodiscard]] std::expected<std::string, kernel::Error> read(const std::string &path) const;
    void invalidate(const std::string &path);

private:
    mutable std::mutex m_mutex;
    mutable std::map<std::string, Entry> m_entries;
};

class GrantedProvider final : public EffectProvider {
public:
    GrantedProvider(std::vector<std::string> grantedFiles,
                    std::map<std::string, std::string> grantedStores,
                    std::shared_ptr<GrantedReadCache> readCache = nullptr);

    [[nodiscard]] std::expected<kernel::Json, kernel::Error> perform(
        const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const override;

private:
    [[nodiscard]] bool isGrantedFile(std::string_view path) const;
    std::vector<std::string> m_grantedFiles;
    std::map<std::string, std::string> m_grantedStores;
    std::shared_ptr<GrantedReadCache> m_readCache;
};

}  // namespace thinking::runtime
