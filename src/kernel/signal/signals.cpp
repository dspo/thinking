#include "kernel/signal/signals.h"

#include <algorithm>
#include <string>

namespace thinking::kernel {

const SignalRecord *findSignal(const SessionState &state, std::string_view key) {
    const auto it = state.signals.find(std::string(key));
    return it == state.signals.end() ? nullptr : &it->second;
}

bool waitTokenSatisfied(const SessionState &state, std::string_view token,
                        const SessionTerminalFn &sessionTerminal) {
    if (token.starts_with("signal:")) {
        const std::string key(token.substr(7));
        return state.signals.contains(key);
    }
    if (token.starts_with("task:")) {
        const std::string id(token.substr(5));
        const auto it = state.tasks.find(id);
        return it != state.tasks.end() &&
               (it->second.status == "done" || it->second.status == "failed");
    }
    if (token.starts_with("session:")) {
        if (!sessionTerminal) return false;
        return sessionTerminal(token.substr(8));
    }
    return false;
}

bool waitingSatisfied(const SessionState &state, const std::vector<std::string> &waitingOn,
                      const SessionTerminalFn &sessionTerminal) {
    if (waitingOn.empty()) return false;
    return std::ranges::all_of(waitingOn, [&](const std::string &token) {
        return waitTokenSatisfied(state, token, sessionTerminal);
    });
}

}  // namespace thinking::kernel
