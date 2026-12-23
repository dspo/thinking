#include "kernel/common/chaos.h"

#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <string_view>

namespace thinking::kernel {

bool chaosEnabled(std::string_view point) {
    const char *target = std::getenv("THINKING_CHAOS_KILL_AT");
    if (target == nullptr) return false;
    return std::string_view(target) == point;
}

void chaosPoint(std::string_view point) {
    if (chaosEnabled(point)) {
        ::_exit(137);
    }
}

}  // namespace thinking::kernel
