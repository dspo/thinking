#pragma once

#include <cstddef>
#include <cstdint>

namespace thinking::runtime::js {

struct JsLimits {
    std::size_t memoryLimitBytes = 256U << 20U;
    std::size_t stackLimitBytes = 1U << 20U;
    std::int64_t timeoutMs = 120000;
};

inline constexpr std::size_t kDefaultMemoryLimit = 256U << 20U;
inline constexpr std::size_t kDefaultStackLimit = 1U << 20U;
inline constexpr std::int64_t kDefaultTimeoutMs = 120000;

}  // namespace thinking::runtime::js
