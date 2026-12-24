#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "kernel/log/open.h"
#include "kernel/view/view.h"
#include "runtime/clock/clock.h"
#include "runtime/effect/granted_provider.h"
#include "runtime/host/command.h"
#include "runtime/host/queue.h"
#include "runtime/js/pool.h"
#include "runtime/js/registry.h"
#include "runtime/mcp/mcp_manager.h"
#include "runtime/textfile/hashline.h"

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
    std::vector<std::string> grantedFiles;
    std::map<std::string, std::string> grantedStores;
    std::shared_ptr<GrantedReadCache> grantedReadCache = std::make_shared<GrantedReadCache>();
    js::JsPool *pool = nullptr;
    std::uint64_t commandSeq = 0;
    // 宿主命令互斥：长活 JS step/effect 期间 runtime 线程主动释放，仅保护短临界区。
    std::mutex commandMutex;
    // 正在执行 step 的会话（该会话的 writable Session 锁由 runtime 持有）；其写命令快速排队。
    std::string activeStepSession;
    std::deque<thinking::CommandEnvelope> pendingCommands;
    mcp::McpManager mcp;

    void requestAbortCancel(const std::string &sessionId) {
        if (sessionId.empty()) return;
        std::scoped_lock lock(m_cancelMutex);
        m_abortCancel.insert(sessionId);
    }
    void clearAbortCancel(const std::string &sessionId) {
        std::scoped_lock lock(m_cancelMutex);
        m_abortCancel.erase(sessionId);
    }
    [[nodiscard]] bool abortCancelRequested(const std::string &sessionId) const {
        std::scoped_lock lock(m_cancelMutex);
        return m_abortCancel.contains(sessionId);
    }

    [[nodiscard]] thinking::edit::SnapshotStore &snapshotStore(const std::string &sessionId) {
        std::scoped_lock lock(m_snapshotMutex);
        auto &slot = m_snapshotStores[sessionId];
        if (slot == nullptr) slot = thinking::edit::SnapshotStore::Create();
        return *slot;
    }

private:
    mutable std::mutex m_cancelMutex;
    std::set<std::string> m_abortCancel;
    std::mutex m_snapshotMutex;
    std::map<std::string, std::unique_ptr<thinking::edit::SnapshotStore>> m_snapshotStores;
};

[[nodiscard]] std::expected<kernel::Json, kernel::Error> dispatchHostCommand(
    HostCommandContext &context, const CommandEnvelope &command);
void emitAfterCommit(HostCommandContext &context, const std::string &sessionId,
                     const kernel::SessionState &state);

}  // namespace thinking::runtime
