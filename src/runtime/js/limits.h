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
inline constexpr std::size_t kSanitizerStackScale = 16U;
inline constexpr std::int64_t kDefaultTimeoutMs = 120000;

// QuickJS 的栈检查基于原生栈帧；sanitizer 插桩放大帧体积（UBSan 在 macOS 上
// 单帧放大尤为明显），逻辑上限仍为 1MiB，按倍率同步放宽原生栈预算（宿主线程栈 64MiB）。
[[nodiscard]] constexpr std::size_t effectiveJsStackLimit(std::size_t logicalBytes) {
#if defined(THINKING_SANITIZER)
    return logicalBytes * kSanitizerStackScale;
#else
    return logicalBytes;
#endif
}

}  // namespace thinking::runtime::js
