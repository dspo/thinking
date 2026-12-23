#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace thinking::kernel {

[[nodiscard]] std::array<std::uint8_t, 32> sha256Bytes(std::string_view data);
[[nodiscard]] std::string sha256Hex(std::string_view data);

}  // namespace thinking::kernel
