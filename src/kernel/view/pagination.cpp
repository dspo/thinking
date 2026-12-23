#include <algorithm>
#include <string>
#include <string_view>

#include "kernel/view/view.h"

namespace thinking::kernel {

namespace {

const Entry &entryOf(const SessionState &state, const std::string &id) {
    return state.entries.at(id);
}

}  // namespace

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

}  // namespace thinking::kernel
