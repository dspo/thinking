#pragma once

#include <expected>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "runtime/effect/provider.h"

namespace thinking::runtime {

class CryptoProvider final : public EffectProvider {
public:
    [[nodiscard]] std::expected<kernel::Json, kernel::Error> perform(
        const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const override;
};

}  // namespace thinking::runtime
