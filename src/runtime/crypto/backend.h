#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"

namespace thinking::runtime::crypto {

[[nodiscard]] std::expected<std::string, kernel::Error> sha256Hex(std::string_view data);
[[nodiscard]] std::expected<std::vector<std::uint8_t>, kernel::Error> randomBytes(
    std::size_t count);

}  // namespace thinking::runtime::crypto
