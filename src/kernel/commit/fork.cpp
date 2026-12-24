#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>

#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "thinking/session.h"

namespace thinking {

namespace {

using kernel::Json;

const Json *metaOf(const kernel::SessionState &state) {
    const auto it = state.docs.find("meta");
    if (it == state.docs.end() || !it->second.value.isObject()) return nullptr;
    return &it->second.value;
}

std::string stringField(const Json *object, std::string_view key, std::string fallback = {}) {
    if (object == nullptr) return fallback;
    const Json *value = object->find(key);
    return value != nullptr && value->isString() ? value->asString() : fallback;
}

}  // namespace

std::expected<std::string, kernel::Error> forkSession(
    const kernel::SessionStore &store, std::string_view parentSessionId,
    std::optional<std::string_view> atEntryId, std::int64_t nowMs,
    std::optional<std::string_view> newSessionId) {
    if (parentSessionId.empty()) {
        return std::unexpected(kernel::Error{"invalid_args", "parent session required"});
    }
    // 父链深度检查（含环）。
    int depth = 0;
    std::set<std::string> visited;
    std::string cursor(parentSessionId);
    while (!cursor.empty()) {
        if (depth >= 16) {
            return std::unexpected(
                kernel::Error{"parent_chain_too_deep", "parent chain exceeds 16 levels"});
        }
        if (!visited.insert(cursor).second) {
            return std::unexpected(kernel::Error{"parent_chain_cycle", "parent chain cycle"});
        }
        auto ro = store.openReadOnly(cursor);
        if (!ro) {
            if (ro.error().code == "not_found" || ro.error().code == "io_error") {
                return std::unexpected(
                    kernel::Error{"parent_missing", "parent session missing: " + cursor});
            }
            return std::unexpected(ro.error());
        }
        const std::string next = stringField(metaOf(ro->state()), "parent");
        if (next.empty()) break;
        cursor = next;
        depth += 1;
    }

    auto parent = store.openReadOnly(parentSessionId);
    if (!parent) {
        if (parent.error().code == "not_found" || parent.error().code == "io_error") {
            return std::unexpected(kernel::Error{
                "parent_missing", "parent session missing: " + std::string(parentSessionId)});
        }
        return std::unexpected(parent.error());
    }
    const kernel::SessionState &parentState = parent->state();
    const Json *parentMeta = metaOf(parentState);
    std::optional<std::string> forkAt;
    if (atEntryId.has_value() && !atEntryId->empty()) {
        const std::string requested(*atEntryId);
        if (!parentState.entries.contains(requested)) {
            return std::unexpected(
                kernel::Error{"invalid_args", "atEntryId not found in parent session"});
        }
        forkAt = requested;
    } else if (parentState.head.has_value()) {
        forkAt = *parentState.head;
    }

    std::string childId;
    if (newSessionId.has_value() && !newSessionId->empty()) {
        childId = std::string(*newSessionId);
        std::error_code ec;
        if (std::filesystem::exists(store.sessionPath(childId), ec)) {
            return std::unexpected(kernel::Error{"already_exists", "session already exists"});
        }
    } else {
        for (int attempt = 0; attempt < 16 && childId.empty(); ++attempt) {
            const std::string candidate = kernel::uuidv7(nowMs + attempt);
            std::error_code ec;
            if (!std::filesystem::exists(store.sessionPath(candidate), ec)) {
                childId = candidate;
            }
        }
        if (childId.empty()) {
            return std::unexpected(kernel::Error{"io_error", "could not allocate fork id"});
        }
    }

    auto created = store.createSession(childId, nowMs);
    if (!created) return std::unexpected(created.error());
    auto child = store.openWritable(childId);
    if (!child) return std::unexpected(child.error());

    Json writableRoots = Json::array();
    if (parentMeta != nullptr) {
        if (const Json *roots = parentMeta->find("writableRoots");
            roots != nullptr && roots->isArray()) {
            writableRoots = *roots;
        }
    }
    Json::Object meta{
        {"sessionId", Json(childId)},
        {"title", Json(stringField(parentMeta, "title", "Forked session"))},
        {"cwd", Json(stringField(parentMeta, "cwd", "/"))},
        {"writableRoots", std::move(writableRoots)},
        {"accessMode", Json(stringField(parentMeta, "accessMode", "full"))},
        {"approvalMode", Json(stringField(parentMeta, "approvalMode", "auto"))},
        {"createdAt", Json(nowMs)},
        {"parent", Json(std::string(parentSessionId))},
        {"forkedFrom", forkAt.has_value() ? Json(*forkAt) : Json(nullptr)},
    };
    auto committed = child->commit({kernel::Op{kernel::DocOp{"meta", 1, Json(std::move(meta))}}});
    if (!committed) return std::unexpected(committed.error());
    return childId;
}

}  // namespace thinking
