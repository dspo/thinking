#include <utility>

#include "kernel/task/scheduler.h"
#include "kernel/view/messages.h"
#include "runtime/host/host_context.h"

namespace thinking::runtime {

void emitAfterCommit(HostCommandContext &context, const std::string &sessionId,
                     const kernel::SessionState &state) {
    const auto managerIt = context.views.find(sessionId);
    if (managerIt != context.views.end()) {
        std::vector<std::string> viewIds;
        for (const auto &[viewId, ownerSession] : context.viewSession) {
            if (ownerSession == sessionId) viewIds.push_back(viewId);
        }
        for (const auto &viewId : viewIds) {
            auto event = managerIt->second.commitEvent(viewId, state);
            if (event) context.events->push(kernel::viewCommitToJson(*event));
        }
    }
    const auto wake = kernel::wakeState(state);
    context.events->push(
        kernel::objectOf({{"type", kernel::Json("wake")},
                          {"session", kernel::Json(sessionId)},
                          {"active", kernel::Json(wake.active)},
                          {"at", wake.at ? kernel::Json(*wake.at) : kernel::Json(nullptr)}}));
}

}  // namespace thinking::runtime
