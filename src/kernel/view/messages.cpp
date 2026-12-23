#include "kernel/view/messages.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace thinking::kernel {

namespace {

bool isDigits(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

}  // namespace

bool isValidLiveTarget(std::string_view target) {
    if (target.starts_with("tools.")) return target.size() > 6 && target.ends_with(".output");
    if (!target.starts_with("partial:")) return false;
    const std::string_view rest = target.substr(8);
    if (rest.ends_with(".text")) {
        const std::string_view prefix = rest.substr(0, rest.size() - 5);
        const std::size_t dot = prefix.rfind('.');
        if (dot == std::string_view::npos || dot == 0 || dot + 1 >= prefix.size()) return false;
        return isDigits(prefix.substr(dot + 1));
    }
    if (rest.ends_with(".thinking")) {
        const std::string_view prefix = rest.substr(0, rest.size() - 9);
        const std::size_t dot = prefix.rfind('.');
        if (dot == std::string_view::npos || dot == 0 || dot + 1 >= prefix.size()) return false;
        return isDigits(prefix.substr(dot + 1));
    }
    return false;
}

Json livePatchToJson(const LivePatchMessage &message) {
    Json::Array deltas;
    deltas.reserve(message.deltas.size());
    for (const auto &delta : message.deltas) {
        deltas.emplace_back(
            objectOf({{"target", Json(delta.target)}, {"append", Json(delta.append)}}));
    }
    Json::Array replace;
    replace.reserve(message.replace.size());
    for (const auto &item : message.replace) {
        replace.emplace_back(objectOf({{"target", Json(item.target)}, {"value", item.value}}));
    }
    Json::Object obj{{"type", Json("live.patch")},
                     {"session", Json(message.session)},
                     {"runId", Json(message.runId)},
                     {"seq", Json(static_cast<std::int64_t>(message.seq))},
                     {"deltas", Json(std::move(deltas))}};
    if (!message.replace.empty()) obj.emplace("replace", Json(std::move(replace)));
    return Json(std::move(obj));
}

std::expected<LivePatchMessage, Error> parseLivePatch(const Json &json) {
    if (!json.isObject()) return std::unexpected(Error{"invalid_live_patch", "not object"});
    const Json *type = json.find("type");
    const Json *session = json.find("session");
    const Json *runId = json.find("runId");
    const Json *seq = json.find("seq");
    const Json *deltas = json.find("deltas");
    if (!type || !type->isString() || type->asString() != "live.patch" || !session ||
        !session->isString() || session->asString().empty() || !runId || !runId->isString() ||
        runId->asString().empty() || !seq || !seq->isInt() || seq->asInt() < 0 || !deltas ||
        !deltas->isArray()) {
        return std::unexpected(Error{"invalid_live_patch", "missing or invalid fields"});
    }
    LivePatchMessage message;
    message.session = session->asString();
    message.runId = runId->asString();
    message.seq = static_cast<std::uint64_t>(seq->asInt());
    for (const auto &item : deltas->asArray()) {
        if (!item.isObject()) {
            return std::unexpected(Error{"invalid_live_patch", "delta not object"});
        }
        const Json *target = item.find("target");
        const Json *append = item.find("append");
        if (!target || !target->isString() || !isValidLiveTarget(target->asString()) || !append ||
            !append->isString()) {
            return std::unexpected(Error{"invalid_live_patch", "invalid delta"});
        }
        message.deltas.push_back(LivePatchDelta{target->asString(), append->asString()});
    }
    if (const Json *replace = json.find("replace")) {
        if (!replace->isArray()) {
            return std::unexpected(Error{"invalid_live_patch", "replace not array"});
        }
        for (const auto &item : replace->asArray()) {
            if (!item.isObject()) {
                return std::unexpected(Error{"invalid_live_patch", "replace item not object"});
            }
            const Json *target = item.find("target");
            const Json *value = item.find("value");
            if (!target || !target->isString() || !isValidLiveTarget(target->asString()) ||
                !value) {
                return std::unexpected(Error{"invalid_live_patch", "invalid replace item"});
            }
            message.replace.push_back(LivePatchReplace{target->asString(), *value});
        }
    }
    return message;
}

Json entryViewJson(const Entry &entry) {
    return objectOf({{"id", Json(entry.id)},
                     {"kind", Json(entry.kind)},
                     {"body", entry.body},
                     {"parentId", entry.parentId ? Json(*entry.parentId) : Json(nullptr)},
                     {"seq", Json(static_cast<std::int64_t>(entry.seq))}});
}

Json taskViewJson(const TaskRecord &task) {
    Json::Array waiting;
    for (const auto &token : task.waitingOn) waiting.emplace_back(token);
    Json::Array locks;
    for (const auto &lock : task.locks) locks.emplace_back(lock);
    return objectOf({{"id", Json(task.id)},
                     {"name", Json(task.name)},
                     {"version", Json(task.version)},
                     {"status", Json(task.status)},
                     {"phase", Json(task.phase)},
                     {"owner", task.owner ? Json(*task.owner) : Json(nullptr)},
                     {"checkpoint", task.checkpoint ? *task.checkpoint : Json(nullptr)},
                     {"waitingOn", Json(std::move(waiting))},
                     {"until", task.until ? Json(*task.until) : Json(nullptr)},
                     {"result", task.result ? *task.result : Json(nullptr)},
                     {"error", Json(task.error)},
                     {"errorKind", task.errorKind.empty() ? Json(nullptr) : Json(task.errorKind)},
                     {"locks", Json(std::move(locks))},
                     {"attempt", Json(task.attempt)},
                     {"createdAt", Json(static_cast<std::int64_t>(task.createdAt))},
                     {"updatedAt", Json(static_cast<std::int64_t>(task.updatedAt))}});
}

Json wakeViewJson(bool active, const std::optional<std::int64_t> &at) {
    return objectOf({{"active", Json(active)}, {"at", at ? Json(*at) : Json(nullptr)}});
}

}  // namespace thinking::kernel
