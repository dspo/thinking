#include "kernel/task/ownership.h"

#include <algorithm>
#include <map>
#include <set>

namespace thinking::kernel {

bool isTerminalStatus(std::string_view status) { return status == "done" || status == "failed"; }

std::vector<std::string> childTaskIds(const SessionState &state, std::string_view parentTaskId) {
    std::vector<std::string> children;
    for (const auto &[id, task] : state.tasks) {
        if (task.owner && *task.owner == parentTaskId) children.push_back(id);
    }
    std::ranges::sort(children);
    return children;
}

std::vector<std::string> ownershipPostOrder(const SessionState &state,
                                            std::string_view rootTaskId) {
    std::vector<std::string> order;
    std::set<std::string> visited;
    const std::function<void(const std::string &)> visit = [&](const std::string &id) {
        if (!visited.insert(id).second) return;
        for (const auto &child : childTaskIds(state, id)) visit(child);
        if (state.tasks.contains(id)) order.push_back(id);
    };
    if (state.tasks.contains(std::string(rootTaskId))) visit(std::string(rootTaskId));
    return order;
}

std::vector<std::string> ownedSessionIds(const SessionState &state, std::string_view taskId) {
    std::vector<std::string> sessions;
    const auto it = state.tasks.find(std::string(taskId));
    if (it == state.tasks.end()) return sessions;
    const auto checkpointOpt = it->second.checkpoint;
    if (!checkpointOpt) return sessions;
    const Json &checkpoint = *checkpointOpt;
    if (!checkpoint.isObject()) return sessions;
    if (const Json *single = checkpoint.find("childSessionId"); single && single->isString()) {
        sessions.push_back(single->asString());
    }
    if (const Json *many = checkpoint.find("childSessionIds"); many && many->isArray()) {
        for (const auto &item : many->asArray()) {
            if (item.isString()) sessions.push_back(item.asString());
        }
    }
    std::ranges::sort(sessions);
    sessions.erase(std::unique(sessions.begin(), sessions.end()), sessions.end());
    return sessions;
}

bool allOwnedTerminal(const SessionState &state, std::string_view taskId,
                      const SessionTerminalFn &sessionTerminal) {
    for (const auto &childId : childTaskIds(state, taskId)) {
        const auto it = state.tasks.find(childId);
        if (it == state.tasks.end() || !isTerminalStatus(it->second.status)) return false;
    }
    const auto sessions = ownedSessionIds(state, taskId);
    return std::ranges::all_of(sessions, [&sessionTerminal](const std::string &sessionId) {
        return sessionTerminal && sessionTerminal(sessionId);
    });
}

}  // namespace thinking::kernel
