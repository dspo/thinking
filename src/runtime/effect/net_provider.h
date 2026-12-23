#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "runtime/effect/provider.h"
#include "runtime/net/curl_multi_loop.h"

namespace thinking::runtime {

struct NetProviderOptions {
    std::size_t maxResponseBytes = 16U << 20U;
    std::int64_t timeoutMs = 60000;
    bool followRedirects = true;
    net::NetDataFn onData;
};

class NetProvider final : public EffectProvider {
public:
    explicit NetProvider(NetProviderOptions options = {});

    [[nodiscard]] std::expected<kernel::Json, kernel::Error> perform(
        const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const override;

private:
    NetProviderOptions m_options;
    mutable std::mutex m_mutex;
    mutable net::CurlMultiLoop m_client;
};

}  // namespace thinking::runtime
