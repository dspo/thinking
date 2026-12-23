#include "kernel/view/view.h"

#include <algorithm>
#include <utility>

namespace thinking::kernel {

namespace {

ViewWindow normalizeWindow(ViewWindow window) {
    if (window.max <= 0) window.max = 100;
    window.min = std::max(window.min, 0);
    window.max = std::max(window.max, window.min);
    return window;
}

const Entry &entryOf(const SessionState &state, const std::string &id) {
    return state.entries.at(id);
}

}  // namespace

Json openViewToJson(const OpenViewResult &result) {
    Json::Array entries;
    entries.reserve(result.entries.size());
    for (const auto &entry : result.entries) entries.emplace_back(entryViewJson(entry));
    Json::Object docs;
    for (const auto &[name, value] : result.docs) docs.emplace(name, value);
    Json::Array tasks;
    tasks.reserve(result.tasks.size());
    for (const auto &task : result.tasks) tasks.emplace_back(taskViewJson(task));
    return objectOf({{"viewId", Json(result.viewId)},
                     {"cursor", Json(static_cast<std::int64_t>(result.cursor))},
                     {"entries", Json(std::move(entries))},
                     {"before", result.before ? Json(*result.before) : Json(nullptr)},
                     {"docs", Json(std::move(docs))},
                     {"tasks", Json(std::move(tasks))},
                     {"wake", wakeViewJson(result.wake.active, result.wake.at)}});
}

Json loadEarlierToJson(const LoadEarlierResult &result) {
    Json::Array items;
    items.reserve(result.items.size());
    for (const auto &entry : result.items) items.emplace_back(entryViewJson(entry));
    return objectOf({{"items", Json(std::move(items))},
                     {"before", result.before ? Json(*result.before) : Json(nullptr)}});
}

Json fillGapToJson(const FillGapResult &result) {
    Json::Array items;
    items.reserve(result.items.size());
    for (const auto &entry : result.items) items.emplace_back(entryViewJson(entry));
    return objectOf({{"items", Json(std::move(items))}});
}

Json viewCommitToJson(const ViewCommitEvent &event) {
    Json::Array entries;
    entries.reserve(event.entries.size());
    for (const auto &entry : event.entries) entries.emplace_back(entryViewJson(entry));
    Json::Array docs;
    docs.reserve(event.docs.size());
    for (const auto &doc : event.docs) {
        docs.emplace_back(objectOf({{"name", Json(doc.name)}, {"value", doc.value}}));
    }
    Json::Array tasks;
    tasks.reserve(event.tasks.size());
    for (const auto &task : event.tasks) tasks.emplace_back(taskViewJson(task));
    Json::Object obj{{"type", Json("view.commit")},
                     {"view", Json(event.view)},
                     {"seq", Json(static_cast<std::int64_t>(event.seq))},
                     {"entries", Json(std::move(entries))},
                     {"docs", Json(std::move(docs))},
                     {"tasks", Json(std::move(tasks))}};
    if (event.before) obj.emplace("before", Json(*event.before));
    if (!event.dropped.empty()) {
        Json::Array dropped;
        for (const auto &id : event.dropped) dropped.emplace_back(id);
        obj.emplace("dropped", Json(std::move(dropped)));
    }
    return Json(std::move(obj));
}

View::View(std::string viewId, std::string sessionId, ViewWindow window)
    : m_viewId(std::move(viewId)),
      m_sessionId(std::move(sessionId)),
      m_window(normalizeWindow(window)) {}

std::vector<std::string> View::filteredOrder(const SessionState &state,
                                             std::optional<std::uint64_t> cursor) const {
    std::vector<std::string> order;
    order.reserve(state.entryOrder.size());
    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it == state.entries.end()) continue;
        if (cursor && it->second.seq > *cursor) continue;
        order.push_back(id);
    }
    return order;
}

std::pair<std::vector<std::string>, std::optional<std::string>> View::windowOf(
    const std::vector<std::string> &order) const {
    if (order.empty()) return {std::vector<std::string>{}, std::nullopt};
    const std::size_t count = std::min(order.size(), static_cast<std::size_t>(m_window.max));
    const std::size_t start = order.size() - count;
    std::vector<std::string> ids(order.begin() + static_cast<std::ptrdiff_t>(start), order.end());
    std::optional<std::string> before;
    if (start > 0) before = order[start - 1];
    return {std::move(ids), before};
}

OpenViewResult View::buildResult(const SessionState &state, std::uint64_t cursorValue,
                                 const std::vector<std::string> &ids,
                                 std::optional<std::string> before) const {
    OpenViewResult result;
    result.viewId = m_viewId;
    result.cursor = cursorValue;
    result.before = std::move(before);
    result.entries.reserve(ids.size());
    for (const auto &id : ids) result.entries.push_back(entryOf(state, id));
    for (const auto &[name, doc] : state.docs) result.docs.emplace(name, doc.value);
    result.tasks.reserve(state.tasks.size());
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        result.tasks.push_back(task);
    }
    result.wake = wakeState(state);
    return result;
}

void View::storeSnapshot(const SessionState &state, const std::vector<std::string> &windowIds,
                         std::optional<std::string> before, std::uint64_t cursorValue) {
    m_windowIds = windowIds;
    m_before = std::move(before);
    m_cursor = cursorValue;
    m_docs.clear();
    for (const auto &[name, doc] : state.docs) m_docs.emplace(name, doc.value);
    m_tasks.clear();
    for (const auto &[id, task] : state.tasks) m_tasks.emplace(id, taskViewJson(task));
}

std::expected<OpenViewResult, Error> View::open(const SessionState &state,
                                                std::optional<std::uint64_t> cursor,
                                                const std::optional<std::set<std::string>> &seen) {
    if (m_closed) return std::unexpected(Error{"view_closed", "view is closed"});
    m_closed = false;
    const std::uint64_t cursorValue = cursor.value_or(state.seq);
    const auto order = filteredOrder(state, cursor);
    auto [ids, before] = windowOf(order);
    std::vector<std::string> visible;
    for (const auto &id : ids) {
        if (seen && seen->contains(id)) continue;
        visible.push_back(id);
    }
    storeSnapshot(state, ids, before, cursorValue);
    return buildResult(state, cursorValue, visible, before);
}

std::expected<OpenViewResult, Error> View::resume(
    const SessionState &state, std::uint64_t cursor,
    const std::optional<std::set<std::string>> &seen) {
    if (m_closed) return std::unexpected(Error{"view_closed", "view is closed"});
    const auto order = filteredOrder(state, std::nullopt);
    auto [windowIds, windowBefore] = windowOf(order);
    std::size_t start = order.size() - windowIds.size();
    if (cursor < state.seq) {
        for (std::size_t i = 0; i < order.size(); ++i) {
            if (entryOf(state, order[i]).seq > cursor) {
                start = std::min(start, i);
                break;
            }
        }
    }
    std::vector<std::string> visibleIds;
    std::size_t firstVisible = order.size();
    for (std::size_t i = start; i < order.size(); ++i) {
        const auto &id = order[i];
        if (seen && seen->contains(id)) continue;
        if (firstVisible == order.size()) firstVisible = i;
        visibleIds.push_back(id);
    }
    std::optional<std::string> before;
    if (firstVisible < order.size() && firstVisible > 0) before = order[firstVisible - 1];
    storeSnapshot(state, windowIds, windowBefore, state.seq);
    return buildResult(state, state.seq, visibleIds, before);
}

std::expected<LoadEarlierResult, Error> View::loadEarlier(const SessionState &state,
                                                          std::string_view before,
                                                          int count) const {
    if (m_closed) return std::unexpected(Error{"view_closed", "view is closed"});
    if (count <= 0) count = 50;
    const auto order = filteredOrder(state, std::nullopt);
    const auto it = std::find(order.begin(), order.end(), std::string(before));
    if (it == order.end()) {
        return std::unexpected(Error{"invalid_view", "before entry not found"});
    }
    const std::size_t index = static_cast<std::size_t>(it - order.begin());
    const std::size_t take = std::min(index + 1, static_cast<std::size_t>(count));
    const std::size_t start = index + 1 - take;
    LoadEarlierResult result;
    for (std::size_t i = start; i <= index; ++i) {
        result.items.push_back(entryOf(state, order[i]));
    }
    if (start > 0) result.before = order[start - 1];
    return result;
}

std::expected<FillGapResult, Error> View::fillGap(const SessionState &state, std::uint64_t fromSeq,
                                                  std::uint64_t toSeq) const {
    if (m_closed) return std::unexpected(Error{"view_closed", "view is closed"});
    if (fromSeq == 0) fromSeq = 1;
    if (fromSeq > toSeq) {
        return std::unexpected(Error{"invalid_gap", "fromSeq must be <= toSeq"});
    }
    FillGapResult result;
    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it == state.entries.end()) continue;
        if (it->second.seq >= fromSeq && it->second.seq <= toSeq) {
            result.items.push_back(it->second);
        }
    }
    return result;
}

std::expected<ViewCommitEvent, Error> View::commitEvent(const SessionState &state) {
    if (m_closed) return std::unexpected(Error{"view_closed", "view is closed"});
    if (state.seq < m_cursor) {
        return std::unexpected(Error{"invalid_view_cursor", "state seq moved backwards"});
    }
    const auto order = filteredOrder(state, std::nullopt);
    auto [newWindowIds, newBefore] = windowOf(order);
    std::set<std::string> oldSet(m_windowIds.begin(), m_windowIds.end());
    std::set<std::string> newSet(newWindowIds.begin(), newWindowIds.end());

    ViewCommitEvent event;
    event.view = m_viewId;
    event.seq = state.seq;
    event.before = newBefore;
    for (const auto &id : newWindowIds) {
        if (!oldSet.contains(id)) event.entries.push_back(entryOf(state, id));
    }
    for (const auto &id : m_windowIds) {
        if (!newSet.contains(id)) event.dropped.push_back(id);
    }
    std::map<std::string, Json> newDocs;
    for (const auto &[name, doc] : state.docs) {
        const auto it = m_docs.find(name);
        if (it == m_docs.end() || canonical(it->second) != canonical(doc.value)) {
            event.docs.push_back(DocChange{name, doc.value});
        }
        newDocs.emplace(name, doc.value);
    }
    std::map<std::string, Json> newTasks;
    for (const auto &[id, task] : state.tasks) {
        Json json = taskViewJson(task);
        const auto it = m_tasks.find(id);
        if (it == m_tasks.end() || canonical(it->second) != canonical(json)) {
            event.tasks.push_back(task);
        }
        newTasks.emplace(id, std::move(json));
    }
    m_windowIds = std::move(newWindowIds);
    m_before = newBefore;
    m_cursor = state.seq;
    m_docs = std::move(newDocs);
    m_tasks = std::move(newTasks);
    return event;
}

ViewManager::ViewManager(std::string sessionId) : m_sessionId(std::move(sessionId)) {}

std::expected<OpenViewResult, Error> ViewManager::openView(
    const SessionState &state, std::optional<std::uint64_t> cursor, ViewWindow window,
    const std::optional<std::set<std::string>> &seen) {
    const std::string viewId = "view-" + std::to_string(m_nextId++);
    View view(viewId, m_sessionId, window);
    auto result = view.open(state, cursor, seen);
    if (!result) return std::unexpected(result.error());
    m_views.emplace(viewId, std::move(view));
    return result;
}

std::expected<LoadEarlierResult, Error> ViewManager::loadEarlier(std::string_view viewId,
                                                                 const SessionState &state,
                                                                 std::string_view before,
                                                                 int count) const {
    const auto it = m_views.find(std::string(viewId));
    if (it == m_views.end()) return std::unexpected(Error{"view_not_found", "unknown view"});
    return it->second.loadEarlier(state, before, count);
}

std::expected<FillGapResult, Error> ViewManager::fillGap(std::string_view viewId,
                                                         const SessionState &state,
                                                         std::uint64_t fromSeq,
                                                         std::uint64_t toSeq) const {
    const auto it = m_views.find(std::string(viewId));
    if (it == m_views.end()) return std::unexpected(Error{"view_not_found", "unknown view"});
    return it->second.fillGap(state, fromSeq, toSeq);
}

std::expected<OpenViewResult, Error> ViewManager::resume(
    std::string_view viewId, const SessionState &state, std::uint64_t cursor,
    const std::optional<std::set<std::string>> &seen) {
    const auto it = m_views.find(std::string(viewId));
    if (it == m_views.end()) return std::unexpected(Error{"view_not_found", "unknown view"});
    return it->second.resume(state, cursor, seen);
}

std::expected<void, Error> ViewManager::closeView(std::string_view viewId) {
    const auto it = m_views.find(std::string(viewId));
    if (it == m_views.end()) return std::unexpected(Error{"view_not_found", "unknown view"});
    it->second.close();
    m_views.erase(it);
    return {};
}

std::expected<ViewCommitEvent, Error> ViewManager::commitEvent(std::string_view viewId,
                                                               const SessionState &state) {
    const auto it = m_views.find(std::string(viewId));
    if (it == m_views.end()) return std::unexpected(Error{"view_not_found", "unknown view"});
    return it->second.commitEvent(state);
}

}  // namespace thinking::kernel
