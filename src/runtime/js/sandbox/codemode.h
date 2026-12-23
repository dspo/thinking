#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"

namespace thinking::runtime::js::sandbox {

struct CodemodeRequest {
    std::string script;
    std::int64_t timeoutMs = 600000;
    std::int64_t nowMs = 0;
    std::string seed;
    kernel::Json toolInfos = kernel::Json::array();
    std::function<std::expected<kernel::Json, kernel::Error>(const std::string &,
                                                             const kernel::Json &)>
        callTool;
    std::function<kernel::Json(const std::string &)> load;
    std::function<void(const std::string &, const kernel::Json &)> store;
    std::function<bool()> cancelled;
};

struct CodemodeResult {
    kernel::Json output;
    kernel::Json calls = kernel::Json::array();
    std::vector<std::string> logs;
};

[[nodiscard]] std::expected<CodemodeResult, kernel::Error> runCodemode(
    const CodemodeRequest &request);

}  // namespace thinking::runtime::js::sandbox
