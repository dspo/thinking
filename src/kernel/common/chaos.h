#pragma once

#include <string_view>

namespace thinking::kernel {

// 混沌注入点：若环境变量 THINKING_CHAOS_KILL_AT 等于 point，则立即 _exit(137)。
void chaosPoint(std::string_view point);
[[nodiscard]] bool chaosEnabled(std::string_view point);

}  // namespace thinking::kernel
