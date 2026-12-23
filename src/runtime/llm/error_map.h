#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "kernel/common/json.h"
#include "runtime/llm/event.h"

namespace thinking::runtime::llm {

enum class ErrorClass { Retryable, Overflow, Fatal };

[[nodiscard]] const char *errorClassName(ErrorClass cls) noexcept;
[[nodiscard]] ErrorClass classifyError(std::string_view message,
                                       std::optional<int> status = std::nullopt,
                                       std::optional<std::string_view> errorType = std::nullopt,
                                       const kernel::Json *errorBody = nullptr);
[[nodiscard]] std::string extractErrorCode(const kernel::Json &errorBody);
[[nodiscard]] bool marksStreamedOutput(const StreamEvent &event);
[[nodiscard]] bool shouldRetry(bool streamedOutput, ErrorClass cls, bool explicitHookRetry = false);

}  // namespace thinking::runtime::llm
