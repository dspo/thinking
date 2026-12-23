#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>

#include "kernel/log/open.h"
#include "kernel/view/view.h"
#include "runtime/clock/clock.h"
#include "runtime/host/command.h"
#include "runtime/host/queue.h"
#include "runtime/js/registry.h"

namespace thinking::runtime {

struct HostCommandContext {
    HostCommandContext(kernel::SessionStore *storeRef, Clock *clockRef, EventQueue *eventsRef)
        : store(storeRef), clock(clockRef), events(eventsRef) {}

    kernel::SessionStore *store;
    Clock *clock;
    EventQueue *events;
    std::map<std::string, kernel::ViewManager> views;
    std::map<std::string, std::string> viewSession;
    std::set<std::string> readOnlySessions;
    runtime::Registry registry;
    std::string extensionsDir;
    std::string builtinsBundlePath;
    std::uint64_t liveSeq = 0;
    std::string hostPlatform;
    std::string hostShell;
};

[[nodiscard]] std::expected<kernel::Json, kernel::Error> dispatchHostCommand(
    HostCommandContext &context, const CommandEnvelope &command);
void emitAfterCommit(HostCommandContext &context, const std::string &sessionId,
                     const kernel::SessionState &state);

}  // namespace thinking::runtime
