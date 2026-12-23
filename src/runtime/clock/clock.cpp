#include "runtime/clock/clock.h"

#include <chrono>
#include <utility>

namespace thinking::runtime {

Clock::Clock(std::function<std::int64_t()> fn) : m_fn(std::move(fn)) {}

std::int64_t Clock::nowMs() const {
    if (m_fn) return m_fn();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace thinking::runtime
