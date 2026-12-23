#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace thinking::kernel {

[[nodiscard]] std::uint64_t xxh3_64(std::string_view data);
[[nodiscard]] std::string hex64(std::uint64_t value);
[[nodiscard]] std::string xxh3_hex(std::string_view data);

}  // namespace thinking::kernel
