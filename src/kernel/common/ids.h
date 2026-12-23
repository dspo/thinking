#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace thinking::kernel {

[[nodiscard]] std::string entryId(std::uint64_t seq, std::uint64_t index);
[[nodiscard]] std::string taskId(std::uint64_t seq, std::uint64_t index);
[[nodiscard]] std::string recipeId(std::uint64_t seq, std::uint64_t index);
[[nodiscard]] std::string effectKey(std::string_view taskId, std::string_view phase,
                                    std::uint64_t ordinal);
[[nodiscard]] std::string uuidv7(std::int64_t tsMs);

[[nodiscard]] bool isValidSemver(std::string_view version);
[[nodiscard]] bool isValidExtensionName(std::string_view name);
[[nodiscard]] bool isValidDocName(std::string_view name);

}  // namespace thinking::kernel
