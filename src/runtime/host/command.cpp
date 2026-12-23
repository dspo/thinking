#include "runtime/host/command.h"

#include <limits>
#include <string>

namespace thinking::runtime {

std::expected<CommandEnvelope, kernel::Error> parseCommandEnvelope(const kernel::Json &json) {
    if (!json.isObject()) {
        return std::unexpected(kernel::Error{"invalid_command", "command must be object"});
    }
    const kernel::Json *id = json.find("id");
    const kernel::Json *cmd = json.find("cmd");
    if (!id || !id->isInt() || id->asInt() < 0 ||
        id->asInt() > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()) ||
        !cmd || !cmd->isString() || cmd->asString().empty()) {
        return std::unexpected(kernel::Error{"invalid_command", "id/cmd fields invalid"});
    }
    CommandEnvelope envelope;
    envelope.id = static_cast<std::uint32_t>(id->asInt());
    envelope.cmd = cmd->asString();
    kernel::Json::Object args;
    for (const auto &[key, value] : json.asObject()) {
        if (key == "id" || key == "cmd") continue;
        args.emplace(key, value);
    }
    envelope.args = kernel::Json(std::move(args));
    return envelope;
}

kernel::Json makeResponse(std::uint32_t id, const kernel::Json &result) {
    return kernel::objectOf({{"id", kernel::Json(static_cast<std::int64_t>(id))},
                             {"ok", kernel::Json(true)},
                             {"result", result}});
}

kernel::Json makeErrorResponse(std::uint32_t id, const kernel::Error &error) {
    return kernel::objectOf(
        {{"id", kernel::Json(static_cast<std::int64_t>(id))},
         {"ok", kernel::Json(false)},
         {"error", kernel::objectOf({{"code", kernel::Json(error.code)},
                                     {"message", kernel::Json(error.message)}})}});
}

}  // namespace thinking::runtime
