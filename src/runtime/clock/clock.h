#pragma once

#include <cstdint>
#include <functional>

namespace thinking::runtime {

class Clock {
public:
    explicit Clock(std::function<std::int64_t()> fn = {});

    [[nodiscard]] std::int64_t nowMs() const;

private:
    std::function<std::int64_t()> m_fn;
};

}  // namespace thinking::runtime
