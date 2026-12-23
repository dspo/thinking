#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"

namespace thinking::runtime::net {

struct NetRequest {
    std::string url;
    std::string method = "GET";
    std::vector<std::string> headers;
    std::optional<std::string> body;
    std::int64_t timeoutMs = 60000;
    std::size_t maxResponseBytes = 16U << 20U;
    bool followRedirects = true;
};

struct NetResponse {
    std::int64_t status = 0;
    std::map<std::string, std::string> headers;
    std::string body;
};

using NetDataFn = std::function<void(std::string_view)>;

[[nodiscard]] bool isHttpsToHttpDowngrade(std::string_view from, std::string_view to);

class CurlMultiLoop {
public:
    explicit CurlMultiLoop(NetDataFn onData = {});
    ~CurlMultiLoop();
    CurlMultiLoop(const CurlMultiLoop &) = delete;
    CurlMultiLoop &operator=(const CurlMultiLoop &) = delete;
    CurlMultiLoop(CurlMultiLoop &&) = delete;
    CurlMultiLoop &operator=(CurlMultiLoop &&) = delete;

    [[nodiscard]] std::expected<NetResponse, kernel::Error> perform(
        const NetRequest &request, const std::function<bool()> &cancelled = {});

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace thinking::runtime::net
