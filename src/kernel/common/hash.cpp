#include "kernel/common/hash.h"

#include <xxhash.h>

#include <array>
#include <format>

namespace thinking::kernel {

std::uint64_t xxh3_64(std::string_view data) {
    return static_cast<std::uint64_t>(XXH3_64bits(data.data(), data.size()));
}

std::string hex64(std::uint64_t value) { return std::format("{:016x}", value); }

std::string xxh3_hex(std::string_view data) { return hex64(xxh3_64(data)); }

}  // namespace thinking::kernel
