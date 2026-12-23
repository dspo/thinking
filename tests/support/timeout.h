#pragma once

#include <chrono>

namespace thinking::test {

// sanitizer 插桩下 QuickJS/进程执行显著变慢；外部轮询/等待上限按比例放宽，
// 不改变被测语义或断言（仅用于等待异步 Host 收敛）。
#if defined(THINKING_SANITIZER)
inline constexpr int kTimeoutScale = 6;
#else
inline constexpr int kTimeoutScale = 1;
#endif

[[nodiscard]] inline std::chrono::milliseconds scaledTimeout(
    std::chrono::milliseconds base) {
    return std::chrono::milliseconds(base.count() * kTimeoutScale);
}

[[nodiscard]] inline std::chrono::milliseconds scaledTimeout(std::int64_t ms) {
    return std::chrono::milliseconds(ms * kTimeoutScale);
}

}  // namespace thinking::test
