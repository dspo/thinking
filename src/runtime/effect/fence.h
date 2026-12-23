#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "runtime/effect/provider.h"

namespace thinking::runtime {

[[nodiscard]] std::expected<std::string, kernel::Error> resolvePath(std::string_view path,
                                                                    std::string_view cwd);
[[nodiscard]] std::string canonicalForFence(std::string_view path);
[[nodiscard]] bool pathWithinRoots(std::string_view canonicalPath,
                                   const std::vector<std::string> &roots);
[[nodiscard]] std::expected<void, kernel::Error> enforceWriteFence(const EffectContext &ctx,
                                                                   std::string_view targetPath);

}  // namespace thinking::runtime
