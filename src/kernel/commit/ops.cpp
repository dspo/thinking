#include "kernel/commit/ops.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <type_traits>
#include <utility>

#include "kernel/common/ids.h"
#include "kernel/state/doc.h"

namespace thinking::kernel {

namespace {

std::expected<std::string, Error> requireString(const Json &obj, std::string_view key,
                                                std::string_view code = "invalid_op") {
    const Json *value = obj.find(key);
    if (!value || !value->isString()) {
        return std::unexpected(
            Error{std::string(code), "missing or invalid string field " + std::string(key)});
    }
    return value->asString();
}

std::expected<const Json *, Error> requireField(const Json &obj, std::string_view key,
                                                std::string_view code = "invalid_op") {
    const Json *value = obj.find(key);
    if (!value) {
        return std::unexpected(Error{std::string(code), "missing field " + std::string(key)});
    }
    return value;
}

bool isLowerHex(std::string_view value, std::size_t length) {
    if (value.size() != length) return false;
    return std::ranges::all_of(
        value, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::expected<std::vector<std::string>, Error> parseStringArray(const Json &value,
                                                                std::string_view what,
                                                                std::string_view code,
                                                                bool nonEmpty = false) {
    if (!value.isArray()) {
        return std::unexpected(Error{std::string(code), std::string(what) + " must be an array"});
    }
    std::vector<std::string> out;
    for (const auto &item : value.asArray()) {
        if (!item.isString()) {
            return std::unexpected(
                Error{std::string(code), std::string(what) + " items must be strings"});
        }
        out.push_back(item.asString());
    }
    if (nonEmpty && out.empty()) {
        return std::unexpected(Error{std::string(code), std::string(what) + " must be non-empty"});
    }
    return out;
}

bool validMessageContent(const Json &content) {
    if (content.isString()) return true;
    if (!content.isArray()) return false;
    return std::ranges::all_of(content.asArray(), [](const Json &block) {
        if (!block.isObject()) return false;
        const Json *type = block.find("type");
        return type && type->isString() && !type->asString().empty();
    });
}

std::expected<void, Error> validateEntryBody(std::string_view kind, const Json &body) {
    if (!body.isObject()) {
        return std::unexpected(Error{"invalid_op", "entry body must be an object"});
    }
    if (kind == "user" || kind == "assistant") {
        const Json *message = body.find("message");
        if (!message || !message->isObject()) {
            return std::unexpected(Error{"invalid_op", "message entry requires message object"});
        }
        const Json *role = message->find("role");
        const Json *content = message->find("content");
        if (!role || !role->isString() || role->asString() != kind) {
            return std::unexpected(Error{"invalid_op", "message role mismatch"});
        }
        if (!content || !validMessageContent(*content)) {
            return std::unexpected(Error{"invalid_op", "invalid message content"});
        }
        if (kind == "assistant") {
            if (const Json *stop = body.find("stopReason"); stop && !stop->isString()) {
                return std::unexpected(Error{"invalid_op", "invalid stopReason"});
            }
        }
    } else if (kind == "tool_result") {
        if (!requireString(body, "toolUseId"))
            return std::unexpected(Error{"invalid_op", "toolUseId"});
        const Json *content = body.find("content");
        if (!content || !validMessageContent(*content)) {
            return std::unexpected(Error{"invalid_op", "invalid tool_result content"});
        }
    } else if (kind == "system") {
        const Json *sections = body.find("sections");
        const Json *text = body.find("text");
        if (!sections || !sections->isArray() || !text || !text->isString()) {
            return std::unexpected(Error{"invalid_op", "invalid system body"});
        }
    } else if (kind == "reset") {
        if (!requireString(body, "reason"))
            return std::unexpected(Error{"invalid_op", "reset reason"});
    } else if (kind == "compaction") {
        if (!requireString(body, "summary") || !requireString(body, "head")) {
            return std::unexpected(Error{"invalid_op", "invalid compaction body"});
        }
    } else if (kind == "context_edit") {
        if (!requireString(body, "target")) {
            return std::unexpected(Error{"invalid_op", "context_edit target"});
        }
        const Json *omit = body.find("omit");
        const Json *replacement = body.find("replacement");
        if (omit && !omit->isBool()) {
            return std::unexpected(Error{"invalid_op", "context_edit omit must be bool"});
        }
        if (replacement && !replacement->isString()) {
            return std::unexpected(Error{"invalid_op", "context_edit replacement must be string"});
        }
    } else if (kind == "custom") {
        if (!requireString(body, "customType")) {
            return std::unexpected(Error{"invalid_op", "customType"});
        }
    } else if (kind == "usage") {
        for (const char *field : {"input", "output", "cacheRead", "cacheWrite"}) {
            const Json *value = body.find(field);
            if (!value || !value->isInt()) {
                return std::unexpected(
                    Error{"invalid_op", std::string("usage field ") + field + " must be int"});
            }
        }
    }
    return {};
}

std::expected<void, Error> validateRecipe(const Json &obj, RecipeOp *out) {
    const Json *v = obj.find("v");
    if (!v || !v->isInt() || v->asInt() != 1) {
        return std::unexpected(Error{"invalid_op", "recipe v must be 1"});
    }
    auto model = requireString(obj, "model");
    auto provider = requireString(obj, "provider");
    auto wire = requireString(obj, "wire");
    auto effort = requireString(obj, "effort");
    if (!model || !provider || !wire || !effort) {
        return std::unexpected(Error{"invalid_op", "recipe missing string fields"});
    }
    if (*effort != "off" && *effort != "low" && *effort != "medium" && *effort != "high" &&
        *effort != "max") {
        return std::unexpected(Error{"invalid_op", "invalid recipe effort"});
    }
    const auto validateHashedList = [&obj](std::string_view field, std::string_view itemName,
                                           bool registry) -> std::expected<Json, Error> {
        const Json *arr = obj.find(field);
        if (!arr || !arr->isArray()) {
            return std::unexpected(Error{"invalid_op", std::string(field) + " must be array"});
        }
        for (const auto &item : arr->asArray()) {
            if (!item.isObject()) {
                return std::unexpected(Error{"invalid_op", "recipe list item must be object"});
            }
            const Json *name = item.find(itemName);
            const Json *hash = item.find("hash");
            if (!name || !name->isString() || !hash || !hash->isString()) {
                return std::unexpected(Error{"invalid_op", "recipe list item fields"});
            }
            if (registry) {
                const Json *version = item.find("version");
                if (!version || !version->isString()) {
                    return std::unexpected(Error{"invalid_op", "registry item version"});
                }
                if (!isLowerHex(hash->asString(), 64)) {
                    return std::unexpected(Error{"invalid_op", "registry hash must be 64 hex"});
                }
            } else if (!isLowerHex(hash->asString(), 16)) {
                return std::unexpected(Error{"invalid_op", "recipe item hash must be 16 hex"});
            }
        }
        return *arr;
    };
    auto sections = validateHashedList("sections", "name", false);
    auto tools = validateHashedList("tools", "name", false);
    auto registry = validateHashedList("registrySnapshot", "name", true);
    if (!sections || !tools || !registry) {
        return std::unexpected(Error{"invalid_op", "recipe hashed list invalid"});
    }
    const Json *toolDeltas = obj.find("toolDeltas");
    const Json *cacheBreakpoints = obj.find("cacheBreakpoints");
    const Json *headers = obj.find("headers");
    if (!toolDeltas || !toolDeltas->isArray() || !cacheBreakpoints ||
        !cacheBreakpoints->isArray() || !headers || !headers->isArray()) {
        return std::unexpected(Error{"invalid_op", "recipe arrays invalid"});
    }
    const Json *contextHead = obj.find("contextHead");
    const bool contextHeadValid =
        contextHead &&
        (contextHead->isNull() || (contextHead->isString() && !contextHead->asString().empty()));
    if (!contextHeadValid) {
        return std::unexpected(Error{"invalid_op", "recipe contextHead invalid"});
    }
    auto bodyHash = requireString(obj, "bodyHash");
    auto url = requireString(obj, "url");
    if (!bodyHash || !url || !isLowerHex(*bodyHash, 16)) {
        return std::unexpected(Error{"invalid_op", "recipe bodyHash/url invalid"});
    }
    out->model = *model;
    out->provider = *provider;
    out->wire = *wire;
    out->effort = *effort;
    out->sections = *sections;
    out->tools = *tools;
    out->toolDeltas = *toolDeltas;
    out->cacheBreakpoints = *cacheBreakpoints;
    if (contextHead->isString()) out->contextHead = contextHead->asString();
    out->registrySnapshot = *registry;
    out->bodyHash = *bodyHash;
    out->url = *url;
    out->headers = *headers;
    return {};
}

}  // namespace

std::expected<Op, Error> parseOp(const Json &json) {
    if (!json.isObject()) {
        return std::unexpected(Error{"invalid_op", "op must be object"});
    }
    const auto opName = requireString(json, "op");
    if (!opName) return std::unexpected(Error{"unsupported_op", "op field missing"});
    if (*opName == "entry") {
        auto kind = requireString(json, "kind");
        if (!kind) return std::unexpected(Error{"invalid_op", "entry kind missing"});
        static constexpr std::array<std::string_view, 9> kinds = {
            "user",       "assistant",    "tool_result", "system", "reset",
            "compaction", "context_edit", "custom",      "usage"};
        if (std::ranges::find(kinds, *kind) == kinds.end()) {
            return std::unexpected(Error{"invalid_op", "unknown entry kind"});
        }
        const auto body = requireField(json, "body");
        if (!body) return std::unexpected(Error{"invalid_op", "entry body missing"});
        auto bodyValid = validateEntryBody(*kind, **body);
        if (!bodyValid) return std::unexpected(bodyValid.error());
        EntryOp result;
        result.kind = *kind;
        result.body = **body;
        if (const Json *parent = json.find("parent"); parent && !parent->isNull()) {
            if (!parent->isString() || parent->asString().empty()) {
                return std::unexpected(Error{"invalid_op", "invalid entry parent"});
            }
            result.parent = parent->asString();
        }
        return Op{std::move(result)};
    }
    if (*opName == "doc") {
        auto name = requireString(json, "name");
        const Json *v = json.find("v");
        const Json *value = json.find("value");
        if (!name || !v || !v->isInt() || !value || !isValidDocName(*name)) {
            return std::unexpected(Error{"invalid_op", "invalid doc op"});
        }
        const bool core = isCoreDocName(*name);
        const bool ext = name->starts_with("x.");
        if (!core && !ext) {
            return std::unexpected(Error{"invalid_op", "unknown doc name"});
        }
        if (core && v->asInt() != 1) {
            return std::unexpected(Error{"doc_version_unsupported", "doc version unsupported"});
        }
        if (v->asInt() < 1) {
            return std::unexpected(Error{"doc_version_unsupported", "doc version invalid"});
        }
        DocOp result;
        result.name = *name;
        result.v = static_cast<int>(v->asInt());
        result.value = *value;
        return Op{std::move(result)};
    }
    if (*opName == "doc_patch") {
        auto name = requireString(json, "name");
        const Json *version = json.find("v");
        const Json *patch = json.find("patch");
        if (!name || !version || !version->isInt() || version->asInt() < 1 || !patch ||
            !patch->isObject()) {
            return std::unexpected(Error{"invalid_op", "doc_patch fields invalid"});
        }
        DocPatchOp result;
        result.name = *name;
        result.v = static_cast<int>(version->asInt());
        result.patch = *patch;
        return Op{std::move(result)};
    }
    if (*opName == "task") {
        auto type = requireString(json, "type", "invalid_task_op");
        auto id = requireString(json, "id", "invalid_task_op");
        if (!type || !id) return std::unexpected(Error{"invalid_task_op", "task type/id missing"});
        TaskOp result;
        result.type = *type;
        result.id = *id;
        const auto readOptString =
            [&json](std::string_view key) -> std::expected<std::optional<std::string>, Error> {
            const Json *value = json.find(key);
            if (!value || value->isNull()) return std::optional<std::string>{};
            if (!value->isString()) {
                return std::unexpected(Error{"invalid_task_op", "field must be string"});
            }
            return std::optional<std::string>{value->asString()};
        };
        if (*type == "create") {
            auto name = requireString(json, "name", "invalid_task_op");
            auto version = requireString(json, "version", "invalid_task_op");
            auto phase = requireString(json, "phase", "invalid_task_op");
            auto owner = readOptString("owner");
            if (!name || !version || !phase || !owner) {
                return std::unexpected(Error{"invalid_task_op", "create missing fields"});
            }
            result.name = *name;
            result.version = *version;
            result.phase = *phase;
            result.owner = *owner;
            if (const Json *cp = json.find("checkpoint"); cp && !cp->isNull())
                result.checkpoint = *cp;
            if (const Json *locks = json.find("locks")) {
                auto parsed = parseStringArray(*locks, "locks", "invalid_task_op");
                if (!parsed) return std::unexpected(parsed.error());
                result.locks = std::move(*parsed);
            }
        } else if (*type == "start") {
            // no additional required fields
        } else if (*type == "wait") {
            const Json *waiting = json.find("waitingOn");
            if (!waiting) return std::unexpected(Error{"invalid_task_op", "waitingOn required"});
            auto parsed = parseStringArray(*waiting, "waitingOn", "invalid_task_op", true);
            if (!parsed) return std::unexpected(parsed.error());
            result.waitingOn = std::move(*parsed);
            auto phase = readOptString("phase");
            if (!phase) return std::unexpected(phase.error());
            result.phase = *phase;
            if (const Json *cp = json.find("checkpoint"); cp && !cp->isNull())
                result.checkpoint = *cp;
        } else if (*type == "sleep") {
            const Json *until = json.find("until");
            if (!until || !until->isInt()) {
                return std::unexpected(Error{"invalid_task_op", "sleep until must be integer"});
            }
            result.until = until->asInt();
            auto phase = readOptString("phase");
            if (!phase) return std::unexpected(phase.error());
            result.phase = *phase;
            if (const Json *cp = json.find("checkpoint"); cp && !cp->isNull())
                result.checkpoint = *cp;
        } else if (*type == "requeue") {
            auto phase = readOptString("phase");
            if (!phase) return std::unexpected(phase.error());
            result.phase = *phase;
            if (const Json *cp = json.find("checkpoint"); cp && !cp->isNull())
                result.checkpoint = *cp;
        } else if (*type == "completing" || *type == "done") {
            if (const Json *res = json.find("result"); res) result.result = *res;
        } else if (*type == "fail") {
            auto error = requireString(json, "error", "invalid_task_op");
            if (!error) return std::unexpected(Error{"invalid_task_op", "fail error required"});
            result.error = *error;
            if (const Json *ek = json.find("errorKind"); ek && !ek->isNull()) {
                if (!ek->isString()) {
                    return std::unexpected(Error{"invalid_task_op", "bad errorKind"});
                }
                const std::string &s = ek->asString();
                if (s != "aborted" && s != "definition_version_mismatch" &&
                    s != "definition_missing" && s != "failed") {
                    return std::unexpected(Error{"invalid_task_op", "unknown errorKind"});
                }
                result.errorKind = s;
            }
        } else if (*type == "upgrade") {
            auto version = requireString(json, "version", "invalid_task_op");
            if (!version)
                return std::unexpected(Error{"invalid_task_op", "upgrade version required"});
            result.version = *version;
            if (const Json *cp = json.find("checkpoint"); cp && !cp->isNull())
                result.checkpoint = *cp;
        } else {
            return std::unexpected(Error{"invalid_task_op", "unknown task op type"});
        }
        return Op{std::move(result)};
    }
    if (*opName == "effect") {
        auto phase = requireString(json, "phase");
        auto key = requireString(json, "key");
        if (!phase || !key || key->empty()) {
            return std::unexpected(Error{"invalid_op", "effect phase/key required"});
        }
        EffectOp result;
        result.phase = *phase;
        result.key = *key;
        const Json *cls = json.find("class");
        if (*phase == "intent") {
            if (!cls || !cls->isString()) {
                return std::unexpected(Error{"invalid_op", "intent class required"});
            }
            const std::string &clsValue = cls->asString();
            if (clsValue != "pure" && clsValue != "idempotent" && clsValue != "atMostOnce") {
                return std::unexpected(Error{"invalid_op", "invalid effect class"});
            }
            auto kind = requireString(json, "kind");
            if (!kind || kind->empty()) {
                return std::unexpected(Error{"invalid_op", "intent kind required"});
            }
            const Json *args = json.find("args");
            result.cls = clsValue;
            result.kind = *kind;
            result.hasArgs = args != nullptr;
            if (args) result.args = *args;
        } else if (*phase == "result") {
            const Json *ok = json.find("ok");
            if (!ok || !ok->isBool()) {
                return std::unexpected(Error{"invalid_op", "effect result ok required"});
            }
            result.ok = ok->asBool();
            if (const Json *value = json.find("value"); value) {
                result.hasValue = true;
                result.value = *value;
            }
            if (!result.ok) {
                auto error = requireString(json, "error");
                if (!error) {
                    return std::unexpected(Error{"invalid_op", "failed result requires error"});
                }
                result.error = *error;
            }
            if (const Json *uncertain = json.find("uncertain"); uncertain) {
                if (!uncertain->isBool()) {
                    return std::unexpected(Error{"invalid_op", "uncertain must be bool"});
                }
                result.uncertain = uncertain->asBool();
            }
        } else {
            return std::unexpected(Error{"invalid_op", "unknown effect phase"});
        }
        return Op{std::move(result)};
    }
    if (*opName == "signal") {
        auto key = requireString(json, "key");
        auto name = requireString(json, "name");
        const Json *version = json.find("version");
        const Json *value = json.find("value");
        if (!key || !name || key->empty() || name->empty() || !version || !version->isInt() ||
            version->asInt() <= 0 || !value) {
            return std::unexpected(Error{"invalid_op", "invalid signal op"});
        }
        SignalOp result;
        result.key = *key;
        result.name = *name;
        result.version = version->asInt();
        result.value = *value;
        return Op{std::move(result)};
    }
    if (*opName == "recipe") {
        RecipeOp result;
        auto valid = validateRecipe(json, &result);
        if (!valid) return std::unexpected(valid.error());
        result.v = 1;
        return Op{std::move(result)};
    }
    return std::unexpected(Error{"unsupported_op", "unknown op " + *opName});
}

namespace {

Json makeReplacePatch(const Json &value) { return objectOf({{"r", value}}); }

}  // namespace

Json diffDocPatch(const Json &oldValue, const Json &newValue) {
    if (oldValue == newValue) return Json::object();
    if (!oldValue.isObject() || !newValue.isObject()) {
        return makeReplacePatch(newValue);
    }
    Json::Array removed;
    for (const auto &[key, value] : oldValue.asObject()) {
        (void)value;
        if (!newValue.asObject().contains(key)) removed.emplace_back(key);
    }
    Json::Object changed;
    for (const auto &[key, value] : newValue.asObject()) {
        const auto oldIt = oldValue.asObject().find(key);
        if (oldIt == oldValue.asObject().end()) {
            changed.emplace(key, makeReplacePatch(value));
            continue;
        }
        if (oldIt->second == value) continue;
        Json child = diffDocPatch(oldIt->second, value);
        if (child.isObject() && child.asObject().empty()) continue;
        changed.emplace(key, std::move(child));
    }
    Json::Object patch;
    if (!removed.empty()) patch.emplace("x", Json(std::move(removed)));
    if (!changed.empty()) patch.emplace("d", Json(std::move(changed)));
    return Json(std::move(patch));
}

std::expected<Json, Error> applyDocPatch(const Json &oldValue, const Json &patch) {
    if (!patch.isObject()) return std::unexpected(Error{"invalid_op", "doc patch not object"});
    if (patch.asObject().empty()) return oldValue;
    if (const Json *replace = patch.find("r"); replace != nullptr && patch.asObject().size() == 1) {
        return *replace;
    }
    if (!oldValue.isObject()) {
        return std::unexpected(Error{"invalid_op", "doc patch target not object"});
    }
    Json::Object result = oldValue.asObject();
    if (const Json *removed = patch.find("x"); removed != nullptr) {
        if (!removed->isArray()) {
            return std::unexpected(Error{"invalid_op", "doc patch remove list invalid"});
        }
        for (const auto &item : removed->asArray()) {
            if (!item.isString()) {
                return std::unexpected(Error{"invalid_op", "doc patch remove key invalid"});
            }
            result.erase(item.asString());
        }
    }
    if (const Json *changed = patch.find("d"); changed != nullptr) {
        if (!changed->isObject()) {
            return std::unexpected(Error{"invalid_op", "doc patch delta invalid"});
        }
        for (const auto &[key, child] : changed->asObject()) {
            const auto oldIt = result.find(key);
            const Json oldChild = oldIt == result.end() ? Json() : oldIt->second;
            auto applied = applyDocPatch(oldChild, child);
            if (!applied) return std::unexpected(applied.error());
            result.insert_or_assign(key, std::move(*applied));
        }
    }
    for (const auto &[key, value] : patch.asObject()) {
        (void)value;
        if (key != "x" && key != "d") {
            return std::unexpected(Error{"invalid_op", "doc patch unknown field"});
        }
    }
    return Json(std::move(result));
}
std::expected<std::vector<Op>, Error> parseOps(const Json &array) {
    if (!array.isArray()) return std::unexpected(Error{"invalid_op", "ops must be array"});
    std::vector<Op> ops;
    ops.reserve(array.asArray().size());
    for (const auto &item : array.asArray()) {
        auto op = parseOp(item);
        if (!op) return std::unexpected(op.error());
        ops.push_back(std::move(*op));
    }
    return ops;
}

Json opToJson(const Op &op) {
    return std::visit(
        [](const auto &value) -> Json {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, EntryOp>) {
                Json::Object obj{
                    {"op", Json("entry")}, {"kind", Json(value.kind)}, {"body", value.body}};
                if (value.parent) obj.emplace("parent", Json(*value.parent));
                return Json(std::move(obj));
            } else if constexpr (std::is_same_v<T, DocOp>) {
                return objectOf({{"op", Json("doc")},
                                 {"name", Json(value.name)},
                                 {"v", Json(value.v)},
                                 {"value", value.value}});
            } else if constexpr (std::is_same_v<T, DocPatchOp>) {
                return objectOf({{"op", Json("doc_patch")},
                                 {"name", Json(value.name)},
                                 {"v", Json(value.v)},
                                 {"patch", value.patch}});
            } else if constexpr (std::is_same_v<T, TaskOp>) {
                Json::Object obj{
                    {"op", Json("task")}, {"type", Json(value.type)}, {"id", Json(value.id)}};
                if (value.name) obj.emplace("name", Json(*value.name));
                if (value.version) obj.emplace("version", Json(*value.version));
                if (value.phase) obj.emplace("phase", Json(*value.phase));
                if (value.owner)
                    obj.emplace("owner", Json(*value.owner));
                else if (value.type == "create")
                    obj.emplace("owner", Json(nullptr));
                if (value.checkpoint) obj.emplace("checkpoint", *value.checkpoint);
                if (!value.locks.empty()) {
                    Json::Array arr;
                    for (const auto &lock : value.locks) arr.push_back(Json(lock));
                    obj.emplace("locks", Json(std::move(arr)));
                }
                if (!value.waitingOn.empty()) {
                    Json::Array arr;
                    for (const auto &item : value.waitingOn) arr.push_back(Json(item));
                    obj.emplace("waitingOn", Json(std::move(arr)));
                }
                if (value.until) obj.emplace("until", Json(*value.until));
                if (value.result) obj.emplace("result", *value.result);
                if (!value.error.empty()) obj.emplace("error", Json(value.error));
                if (value.errorKind) obj.emplace("errorKind", Json(*value.errorKind));
                return Json(std::move(obj));
            } else if constexpr (std::is_same_v<T, EffectOp>) {
                Json::Object obj{
                    {"op", Json("effect")}, {"phase", Json(value.phase)}, {"key", Json(value.key)}};
                if (value.phase == "intent") {
                    obj.emplace("class", Json(value.cls));
                    obj.emplace("kind", Json(value.kind));
                    if (value.hasArgs) obj.emplace("args", value.args);
                } else {
                    obj.emplace("ok", Json(value.ok));
                    if (value.hasValue) obj.emplace("value", value.value);
                    if (!value.ok) obj.emplace("error", Json(value.error));
                    if (value.uncertain) obj.emplace("uncertain", Json(true));
                }
                return Json(std::move(obj));
            } else if constexpr (std::is_same_v<T, SignalOp>) {
                return objectOf({{"op", Json("signal")},
                                 {"key", Json(value.key)},
                                 {"name", Json(value.name)},
                                 {"version", Json(value.version)},
                                 {"value", value.value}});
            } else {
                return objectOf(
                    {{"op", Json("recipe")},
                     {"v", Json(value.v)},
                     {"model", Json(value.model)},
                     {"provider", Json(value.provider)},
                     {"wire", Json(value.wire)},
                     {"effort", Json(value.effort)},
                     {"sections", value.sections},
                     {"tools", value.tools},
                     {"toolDeltas", value.toolDeltas},
                     {"cacheBreakpoints", value.cacheBreakpoints},
                     {"contextHead", value.contextHead ? Json(*value.contextHead) : Json(nullptr)},
                     {"registrySnapshot", value.registrySnapshot},
                     {"bodyHash", Json(value.bodyHash)},
                     {"url", Json(value.url)},
                     {"headers", value.headers}});
            }
        },
        op);
}

Json opsToJson(const std::vector<Op> &ops) {
    Json::Array arr;
    arr.reserve(ops.size());
    for (const auto &op : ops) arr.push_back(opToJson(op));
    return Json(std::move(arr));
}

}  // namespace thinking::kernel
