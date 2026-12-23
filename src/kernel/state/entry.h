#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "kernel/common/json.h"

namespace thinking::kernel {

struct Entry {
    std::string id;
    std::string kind;
    Json body = Json::object();
    std::optional<std::string> parentId;
    std::uint64_t seq = 0;
};

}  // namespace thinking::kernel
