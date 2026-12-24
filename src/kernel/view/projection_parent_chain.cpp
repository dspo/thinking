#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel/view/parent_chain.h"

namespace thinking::kernel {

namespace {

constexpr int kMaxParentDepth = 16;

const Json *metaOf(const SessionState &state) {
    const auto it = state.docs.find("meta");
    if (it == state.docs.end() || !it->second.value.isObject()) return nullptr;
    return &it->second.value;
}

std::string stringField(const Json *object, std::string_view key) {
    if (object == nullptr) return {};
    const Json *value = object->find(key);
    return value != nullptr && value->isString() ? value->asString() : std::string();
}

std::expected<SessionState, Error> composeRecursive(const SessionStore &store,
                                                    std::string_view sessionId,
                                                    const SessionState &ownState, int depth,
                                                    std::set<std::string> &visiting) {
    const Json *meta = metaOf(ownState);
    const std::string parentId = stringField(meta, "parent");
    if (parentId.empty()) return ownState;
    if (depth >= kMaxParentDepth) {
        return std::unexpected(Error{"parent_chain_too_deep", "parent chain exceeds 16 levels"});
    }
    if (!visiting.insert(std::string(sessionId)).second) {
        return std::unexpected(Error{"parent_chain_cycle", "parent chain cycle"});
    }
    auto parentOwn = store.openReadOnly(parentId);
    if (!parentOwn) {
        if (parentOwn.error().code == "not_found" || parentOwn.error().code == "io_error") {
            return std::unexpected(Error{"parent_missing", "parent session missing: " + parentId});
        }
        return std::unexpected(parentOwn.error());
    }
    auto parentEffective =
        composeRecursive(store, parentId, parentOwn->state(), depth + 1, visiting);
    visiting.erase(std::string(sessionId));
    if (!parentEffective) return std::unexpected(parentEffective.error());

    const std::string forkedFrom = stringField(meta, "forkedFrom");
    std::vector<std::string> prefix;
    if (!forkedFrom.empty()) {
        const auto it = std::find(parentEffective->entryOrder.begin(),
                                  parentEffective->entryOrder.end(), forkedFrom);
        if (it == parentEffective->entryOrder.end()) {
            return std::unexpected(
                Error{"invalid_fork_point", "forkedFrom entry not found in parent chain"});
        }
        const std::size_t index =
            static_cast<std::size_t>(it - parentEffective->entryOrder.begin());
        prefix.assign(parentEffective->entryOrder.begin(),
                      parentEffective->entryOrder.begin() + static_cast<std::ptrdiff_t>(index + 1));
    }

    SessionState merged = ownState;
    merged.entries.clear();
    merged.entryOrder.clear();
    for (const auto &id : prefix) {
        const auto it = parentEffective->entries.find(id);
        if (it == parentEffective->entries.end()) continue;
        merged.entries.emplace(id, it->second);
        merged.entryOrder.push_back(id);
    }
    const std::string prefixTail =
        merged.entryOrder.empty() ? std::string() : merged.entryOrder.back();
    std::map<std::string, std::string> remap;
    for (const auto &oldId : ownState.entryOrder) {
        const auto it = ownState.entries.find(oldId);
        if (it == ownState.entries.end()) continue;
        std::string newId = oldId;
        if (merged.entries.contains(newId)) {
            newId = oldId + "@" + std::string(sessionId);
            int suffix = 1;
            while (merged.entries.contains(newId)) {
                newId = oldId + "@" + std::string(sessionId) + "-" + std::to_string(suffix++);
            }
        }
        remap.emplace(oldId, newId);
        Entry entry = it->second;
        const bool hasParent = entry.parentId.has_value() && !entry.parentId->empty();
        if (hasParent) {
            if (const auto mapped = remap.find(*entry.parentId); mapped != remap.end()) {
                entry.parentId = mapped->second;
            }
        } else if (!prefixTail.empty()) {
            entry.parentId = prefixTail;
        }
        entry.id = newId;
        merged.entries.emplace(newId, std::move(entry));
        merged.entryOrder.push_back(newId);
    }
    if (ownState.head.has_value()) {
        const auto mapped = remap.find(*ownState.head);
        merged.head =
            mapped != remap.end() ? std::optional<std::string>(mapped->second) : ownState.head;
    } else if (!prefixTail.empty()) {
        merged.head = prefixTail;
    }
    return merged;
}

}  // namespace

std::expected<std::optional<SessionState>, Error> composeEffectiveState(
    const SessionStore &store, std::string_view sessionId, const SessionState &ownState) {
    const Json *meta = metaOf(ownState);
    if (stringField(meta, "parent").empty()) return std::nullopt;
    std::set<std::string> visiting;
    auto composed = composeRecursive(store, sessionId, ownState, 0, visiting);
    if (!composed) return std::unexpected(composed.error());
    return std::optional<SessionState>(std::move(*composed));
}

std::expected<SessionState, Error> effectiveSessionState(const SessionStore &store,
                                                         std::string_view sessionId) {
    auto own = store.openReadOnly(sessionId);
    if (!own) return std::unexpected(own.error());
    auto composed = composeEffectiveState(store, sessionId, own->state());
    if (!composed) return std::unexpected(composed.error());
    if (composed->has_value()) return std::move(composed->value());
    return own->state();
}

}  // namespace thinking::kernel
