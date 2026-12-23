#pragma once

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "kernel/state/state.h"
#include "kernel/task/scheduler.h"
#include "kernel/view/messages.h"

namespace thinking::kernel {

struct ViewWindow {
    int max = 100;
    int min = 50;
};

struct OpenViewResult {
    std::string viewId;
    std::uint64_t cursor = 0;
    std::vector<Entry> entries;
    std::optional<std::string> before;
    std::map<std::string, Json> docs;
    std::vector<TaskRecord> tasks;
    WakeState wake;
};

struct LoadEarlierResult {
    std::vector<Entry> items;
    std::optional<std::string> before;
};

struct FillGapResult {
    std::vector<Entry> items;
};

struct DocChange {
    std::string name;
    Json value;
};

struct ViewCommitEvent {
    std::string view;
    std::uint64_t seq = 0;
    std::vector<Entry> entries;
    std::optional<std::string> before;
    std::vector<DocChange> docs;
    std::vector<TaskRecord> tasks;
    std::vector<std::string> dropped;
};

[[nodiscard]] Json openViewToJson(const OpenViewResult &result);
[[nodiscard]] Json loadEarlierToJson(const LoadEarlierResult &result);
[[nodiscard]] Json fillGapToJson(const FillGapResult &result);
[[nodiscard]] Json viewCommitToJson(const ViewCommitEvent &event);

class View {
public:
    View(std::string viewId, std::string sessionId, ViewWindow window = {});

    [[nodiscard]] std::expected<OpenViewResult, Error> open(
        const SessionState &state, std::optional<std::uint64_t> cursor = std::nullopt,
        const std::optional<std::set<std::string>> &seen = std::nullopt);
    [[nodiscard]] std::expected<OpenViewResult, Error> resume(
        const SessionState &state, std::uint64_t cursor,
        const std::optional<std::set<std::string>> &seen = std::nullopt);
    [[nodiscard]] std::expected<LoadEarlierResult, Error> loadEarlier(const SessionState &state,
                                                                      std::string_view before,
                                                                      int count = 50) const;
    [[nodiscard]] std::expected<FillGapResult, Error> fillGap(const SessionState &state,
                                                              std::uint64_t fromSeq,
                                                              std::uint64_t toSeq) const;
    [[nodiscard]] std::expected<ViewCommitEvent, Error> commitEvent(const SessionState &state);

    [[nodiscard]] const std::string &viewId() const { return m_viewId; }
    [[nodiscard]] const std::string &sessionId() const { return m_sessionId; }
    [[nodiscard]] std::uint64_t cursor() const { return m_cursor; }
    [[nodiscard]] bool closed() const { return m_closed; }
    void close() { m_closed = true; }

private:
    [[nodiscard]] std::vector<std::string> filteredOrder(const SessionState &state,
                                                         std::optional<std::uint64_t> cursor) const;
    [[nodiscard]] std::pair<std::vector<std::string>, std::optional<std::string>> windowOf(
        const std::vector<std::string> &order) const;
    OpenViewResult buildResult(const SessionState &state, std::uint64_t cursorValue,
                               const std::vector<std::string> &ids,
                               std::optional<std::string> before) const;
    void storeSnapshot(const SessionState &state, const std::vector<std::string> &windowIds,
                       std::optional<std::string> before, std::uint64_t cursorValue);

    std::string m_viewId;
    std::string m_sessionId;
    ViewWindow m_window;
    std::uint64_t m_cursor = 0;
    bool m_closed = false;
    std::vector<std::string> m_windowIds;
    std::optional<std::string> m_before;
    std::map<std::string, Json> m_docs;
    std::map<std::string, Json> m_tasks;
};

class ViewManager {
public:
    explicit ViewManager(std::string sessionId);

    [[nodiscard]] std::expected<OpenViewResult, Error> openView(
        const SessionState &state, std::optional<std::uint64_t> cursor = std::nullopt,
        ViewWindow window = {}, const std::optional<std::set<std::string>> &seen = std::nullopt);
    [[nodiscard]] std::expected<LoadEarlierResult, Error> loadEarlier(std::string_view viewId,
                                                                      const SessionState &state,
                                                                      std::string_view before,
                                                                      int count = 50) const;
    [[nodiscard]] std::expected<FillGapResult, Error> fillGap(std::string_view viewId,
                                                              const SessionState &state,
                                                              std::uint64_t fromSeq,
                                                              std::uint64_t toSeq) const;
    [[nodiscard]] std::expected<OpenViewResult, Error> resume(
        std::string_view viewId, const SessionState &state, std::uint64_t cursor,
        const std::optional<std::set<std::string>> &seen = std::nullopt);
    [[nodiscard]] std::expected<void, Error> closeView(std::string_view viewId);
    [[nodiscard]] std::expected<ViewCommitEvent, Error> commitEvent(std::string_view viewId,
                                                                    const SessionState &state);
    [[nodiscard]] std::size_t size() const { return m_views.size(); }

private:
    std::string m_sessionId;
    std::uint64_t m_nextId = 1;
    std::map<std::string, View> m_views;
};

}  // namespace thinking::kernel
