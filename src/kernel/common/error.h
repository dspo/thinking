#pragma once

#include <string>
#include <string_view>
#include <utility>

namespace thinking::kernel {

struct Error {
    std::string code;
    std::string message;

    [[nodiscard]] bool operator==(const Error &other) const = default;
};

[[nodiscard]] inline Error makeError(std::string code, std::string message) {
    return Error{std::move(code), std::move(message)};
}

}  // namespace thinking::kernel
