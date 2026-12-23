#pragma once

#include <map>
#include <string>
#include <vector>

#include "runtime/effect/provider.h"

namespace thinking::runtime {

class GrantedProvider final : public EffectProvider {
public:
    GrantedProvider(std::vector<std::string> grantedFiles,
                    std::map<std::string, std::string> grantedStores);

    [[nodiscard]] std::expected<kernel::Json, kernel::Error> perform(
        const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const override;

private:
    [[nodiscard]] bool isGrantedFile(std::string_view path) const;
    std::vector<std::string> m_grantedFiles;
    std::map<std::string, std::string> m_grantedStores;
};

}  // namespace thinking::runtime
