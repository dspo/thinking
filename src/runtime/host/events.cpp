#include <algorithm>
#include <utility>

#include "kernel/task/scheduler.h"
#include "kernel/view/messages.h"
#include "kernel/view/parent_chain.h"
#include "kernel/view/view.h"
#include "runtime/host/host_context.h"

namespace thinking::runtime {

using kernel::Json;

void emitAfterCommit(HostCommandContext &context, const std::string &sessionId,
                     const kernel::SessionState &state) {
    const auto managerIt = context.views.find(sessionId);
    if (managerIt != context.views.end()) {
        std::vector<std::string> viewIds;
        for (const auto &[viewId, ownerSession] : context.viewSession) {
            if (ownerSession == sessionId) viewIds.push_back(viewId);
        }
        auto effective = kernel::composeEffectiveState(*context.store, sessionId, state);
        const kernel::SessionState &viewState =
            effective && effective->has_value() ? (*effective).value() : state;
        for (const auto &viewId : viewIds) {
            auto event = managerIt->second.commitEvent(viewId, viewState);
            if (event) {
                Json payload = kernel::viewCommitToJson(*event);
                if (payload.isObject()) payload.asObject().emplace("session", Json(sessionId));
                context.events->push(std::move(payload));
            }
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
