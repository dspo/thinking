#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "kernel/common/json.h"

namespace thinking::kernel {

struct RecipeRecord {
    std::string id;
    std::uint64_t seq = 0;
    std::string model;
    std::string provider;
    std::string wire;
    std::string effort;
    Json sections = Json::array();
    Json tools = Json::array();
    Json toolDeltas = Json::array();
    Json cacheBreakpoints = Json::array();
    std::optional<std::string> contextHead;
    Json registrySnapshot = Json::array();
    std::string bodyHash;
    std::string url;
    Json headers = Json::array();
};

struct RecipeOp;

[[nodiscard]] std::expected<void, Error> validateRecipeOp(const RecipeOp &op);

}  // namespace thinking::kernel
