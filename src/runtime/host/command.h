#pragma once

#include <cstdint>
#include <expected>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "thinking/host.h"

namespace thinking::runtime {

[[nodiscard]] std::expected<CommandEnvelope, kernel::Error> parseCommandEnvelope(
    const kernel::Json &json);
[[nodiscard]] kernel::Json makeResponse(std::uint32_t id, const kernel::Json &result);
[[nodiscard]] kernel::Json makeErrorResponse(std::uint32_t id, const kernel::Error &error);

}  // namespace thinking::runtime
