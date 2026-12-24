#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "kernel/common/hash.h"
#include "kernel/state/fold.h"

namespace thinking::kernel {

namespace {

Json optStringJson(const std::optional<std::string> &value) {
    return value ? Json(*value) : Json(nullptr);
}

Json optJsonValue(const std::optional<Json> &value) { return value ? *value : Json(nullptr); }

Json taskToJson(const TaskRecord &task) {
    Json::Array waiting;
    for (const auto &token : task.waitingOn) waiting.emplace_back(token);
    Json::Array locks;
    for (const auto &lock : task.locks) locks.emplace_back(lock);
    Json::Object obj{
        {"id", Json(task.id)},
        {"name", Json(task.name)},
        {"version", Json(task.version)},
        {"status", Json(task.status)},
        {"phase", Json(task.phase)},
        {"owner", optStringJson(task.owner)},
        {"checkpoint", optJsonValue(task.checkpoint)},
        {"waitingOn", Json(std::move(waiting))},
        {"until", task.until ? Json(*task.until) : Json(nullptr)},
        {"result", optJsonValue(task.result)},
        {"error", Json(task.error)},
        {"errorKind", task.errorKind.empty() ? Json(nullptr) : Json(task.errorKind)},
        {"locks", Json(std::move(locks))},
        {"attempt", Json(task.attempt)},
        {"createdAt", Json(static_cast<std::int64_t>(task.createdAt))},
        {"updatedAt", Json(static_cast<std::int64_t>(task.updatedAt))},
    };
    return Json(std::move(obj));
}

Json effectToJson(const EffectRecord &effect) {
    Json::Object obj{
        {"key", Json(effect.key)},
        {"class", Json(effect.cls)},
        {"kind", Json(effect.kind)},
        {"hasIntent", Json(effect.hasIntent)},
        {"args", effect.args},
        {"intentAt",
         effect.hasIntent ? Json(static_cast<std::int64_t>(effect.intentAt)) : Json(nullptr)},
    };
    if (effect.result) {
        const auto &result = *effect.result;
        obj.emplace("result", objectOf({{"ok", Json(result.ok)},
                                        {"value", result.value},
                                        {"error", Json(result.error)},
                                        {"uncertain", Json(result.uncertain)},
                                        {"at", Json(static_cast<std::int64_t>(result.at))}}));
    } else {
        obj.emplace("result", Json(nullptr));
    }
    return Json(std::move(obj));
}

Json recipeToJson(const RecipeRecord &recipe) {
    return objectOf({{"id", Json(recipe.id)},
                     {"seq", Json(static_cast<std::int64_t>(recipe.seq))},
                     {"model", Json(recipe.model)},
                     {"provider", Json(recipe.provider)},
                     {"wire", Json(recipe.wire)},
                     {"effort", Json(recipe.effort)},
                     {"sections", recipe.sections},
                     {"tools", recipe.tools},
                     {"toolDeltas", recipe.toolDeltas},
                     {"cacheBreakpoints", recipe.cacheBreakpoints},
                     {"contextHead", optStringJson(recipe.contextHead)},
                     {"registrySnapshot", recipe.registrySnapshot},
                     {"bodyHash", Json(recipe.bodyHash)},
                     {"url", Json(recipe.url)},
                     {"headers", recipe.headers}});
}

std::expected<std::string, Error> readString(const Json &obj, std::string_view key,
                                             bool allowNull = false) {
    const Json *value = obj.find(key);
    if (!value || (!allowNull && !value->isString())) {
        return std::unexpected(Error{"log_corrupt", "state field " + std::string(key)});
    }
    if (value->isNull()) return std::string();
    if (!value->isString()) {
        return std::unexpected(Error{"log_corrupt", "state field type " + std::string(key)});
    }
    return value->asString();
}

std::expected<std::int64_t, Error> readInt(const Json &obj, std::string_view key) {
    const Json *value = obj.find(key);
    if (!value || !value->isInt()) {
        return std::unexpected(Error{"log_corrupt", "state int field " + std::string(key)});
    }
    return value->asInt();
}

std::expected<bool, Error> readBool(const Json &obj, std::string_view key) {
    const Json *value = obj.find(key);
    if (!value || !value->isBool()) {
        return std::unexpected(Error{"log_corrupt", "state bool field " + std::string(key)});
    }
    return value->asBool();
}

std::expected<std::vector<std::string>, Error> readStringList(const Json &obj,
                                                              std::string_view key) {
    const Json *value = obj.find(key);
    if (!value || !value->isArray()) {
        return std::unexpected(Error{"log_corrupt", "state array field " + std::string(key)});
    }
    std::vector<std::string> out;
    for (const auto &item : value->asArray()) {
        if (!item.isString()) {
            return std::unexpected(Error{"log_corrupt", "state string item " + std::string(key)});
        }
        out.push_back(item.asString());
    }
    return out;
}

std::optional<Json> optField(const Json &obj, std::string_view key) {
    const Json *value = obj.find(key);
    if (!value || value->isNull()) return std::nullopt;
    return *value;
}

std::expected<Entry, Error> entryFromJson(std::string_view key, const Json &value) {
    if (!value.isObject()) return std::unexpected(Error{"log_corrupt", "entry not object"});
    const auto id = readString(value, "id");
    const auto kind = readString(value, "kind");
    const Json *body = value.find("body");
    const auto seq = readInt(value, "seq");
    if (!id || !kind || !body || !body->isObject() || !seq || *seq < 0) {
        return std::unexpected(Error{"log_corrupt", "entry fields invalid"});
    }
    if (*id != key) return std::unexpected(Error{"log_corrupt", "entry key mismatch"});
    Entry entry;
    entry.id = *id;
    entry.kind = *kind;
    entry.body = *body;
    entry.seq = static_cast<std::uint64_t>(*seq);
    if (const Json *parent = value.find("parentId"); parent && !parent->isNull()) {
        if (!parent->isString()) {
            return std::unexpected(Error{"log_corrupt", "entry parent invalid"});
        }
        entry.parentId = parent->asString();
    }
    return entry;
}

std::expected<TaskRecord, Error> taskFromJson(std::string_view key, const Json &value) {
    if (!value.isObject()) return std::unexpected(Error{"log_corrupt", "task not object"});
    TaskRecord task;
    auto id = readString(value, "id");
    auto name = readString(value, "name");
    auto version = readString(value, "version");
    auto status = readString(value, "status");
    auto phase = readString(value, "phase");
    auto error = readString(value, "error");
    auto attempt = readInt(value, "attempt");
    auto createdAt = readInt(value, "createdAt");
    auto updatedAt = readInt(value, "updatedAt");
    auto waitingOn = readStringList(value, "waitingOn");
    auto locks = readStringList(value, "locks");
    if (!id || !name || !version || !status || !phase || !error || !attempt || !createdAt ||
        !updatedAt || !waitingOn || !locks) {
        return std::unexpected(Error{"log_corrupt", "task fields invalid"});
    }
    if (*id != key) return std::unexpected(Error{"log_corrupt", "task key mismatch"});
    task.id = *id;
    task.name = *name;
    task.version = *version;
    task.status = *status;
    task.phase = *phase;
    task.error = *error;
    task.attempt = static_cast<int>(*attempt);
    task.createdAt = static_cast<std::uint64_t>(*createdAt);
    task.updatedAt = static_cast<std::uint64_t>(*updatedAt);
    task.waitingOn = std::move(*waitingOn);
    task.locks = std::move(*locks);
    if (const Json *owner = value.find("owner"); owner && !owner->isNull()) {
        if (!owner->isString()) return std::unexpected(Error{"log_corrupt", "task owner"});
        task.owner = owner->asString();
    }
    if (const Json *until = value.find("until"); until && !until->isNull()) {
        if (!until->isInt()) return std::unexpected(Error{"log_corrupt", "task until"});
        task.until = until->asInt();
    }
    if (const Json *kind = value.find("errorKind"); kind && !kind->isNull()) {
        if (!kind->isString()) return std::unexpected(Error{"log_corrupt", "task errorKind"});
        task.errorKind = kind->asString();
    }
    task.checkpoint = optField(value, "checkpoint");
    task.result = optField(value, "result");
    return task;
}

}  // namespace

namespace {

void appendEntriesFields(Json::Object &root, const SessionState &state) {
    Json::Object entries;
    for (const auto &[id, entry] : state.entries) {
        Json::Object obj{
            {"id", Json(entry.id)},
            {"kind", Json(entry.kind)},
            {"body", entry.body},
            {"parentId", optStringJson(entry.parentId)},
            {"seq", Json(static_cast<std::int64_t>(entry.seq))},
        };
        entries.emplace(id, Json(std::move(obj)));
    }
    root.emplace("entries", Json(std::move(entries)));
    Json::Array entryOrder;
    for (const auto &id : state.entryOrder) entryOrder.emplace_back(id);
    root.emplace("entryOrder", Json(std::move(entryOrder)));
    root.emplace("head", optStringJson(state.head));
}

void appendMutableFields(Json::Object &root, const SessionState &state) {
    Json::Object docs;
    for (const auto &[name, doc] : state.docs) {
        docs.emplace(name, objectOf({{"v", Json(doc.v)}, {"value", doc.value}}));
    }
    root.emplace("docs", Json(std::move(docs)));
    Json::Object tasks;
    for (const auto &[id, task] : state.tasks) tasks.emplace(id, taskToJson(task));
    root.emplace("tasks", Json(std::move(tasks)));
    Json::Object effects;
    for (const auto &[key, effect] : state.effects) effects.emplace(key, effectToJson(effect));
    root.emplace("effects", Json(std::move(effects)));
    Json::Object signals;
    for (const auto &[key, signal] : state.signals) {
        signals.emplace(key, objectOf({{"key", Json(signal.key)},
                                       {"name", Json(signal.name)},
                                       {"version", Json(signal.version)},
                                       {"value", signal.value},
                                       {"seq", Json(static_cast<std::int64_t>(signal.seq))}}));
    }
    root.emplace("signals", Json(std::move(signals)));
    Json::Object recipes;
    for (const auto &[id, recipe] : state.recipes) recipes.emplace(id, recipeToJson(recipe));
    root.emplace("recipes", Json(std::move(recipes)));
    Json::Object counters;
    for (const auto &[name, value] : state.counters) counters.emplace(name, Json(value));
    root.emplace("counters", Json(std::move(counters)));
}

std::expected<void, Error> parseEntriesFields(const Json &json, SessionState *state) {
    const Json *entries = json.find("entries");
    const Json *entryOrder = json.find("entryOrder");
    if (!entries || !entries->isObject() || !entryOrder || !entryOrder->isArray()) {
        return std::unexpected(Error{"log_corrupt", "state entries invalid"});
    }
    for (const auto &[id, value] : entries->asObject()) {
        auto entry = entryFromJson(id, value);
        if (!entry) return std::unexpected(entry.error());
        state->entries.emplace(id, std::move(*entry));
    }
    std::set<std::string> seenOrder;
    for (const auto &item : entryOrder->asArray()) {
        if (!item.isString() || !state->entries.contains(item.asString()) ||
            !seenOrder.insert(item.asString()).second) {
            return std::unexpected(Error{"log_corrupt", "state entryOrder invalid"});
        }
        state->entryOrder.push_back(item.asString());
    }
    if (state->entryOrder.size() != state->entries.size()) {
        return std::unexpected(Error{"log_corrupt", "state entryOrder incomplete"});
    }
    if (const Json *head = json.find("head"); head && !head->isNull()) {
        if (!head->isString() || !state->entries.contains(head->asString())) {
            return std::unexpected(Error{"log_corrupt", "state head invalid"});
        }
        state->head = head->asString();
    }
    return {};
}

std::expected<void, Error> parseMutableFields(const Json &json, SessionState *state) {
    const Json *docs = json.find("docs");
    if (!docs || !docs->isObject()) {
        return std::unexpected(Error{"log_corrupt", "state docs invalid"});
    }
    for (const auto &[name, value] : docs->asObject()) {
        if (!value.isObject()) return std::unexpected(Error{"log_corrupt", "doc not object"});
        auto v = readInt(value, "v");
        const Json *docValue = value.find("value");
        if (!v || *v < 1 || !docValue) {
            return std::unexpected(Error{"log_corrupt", "doc fields invalid"});
        }
        state->docs.emplace(name, DocRecord{static_cast<int>(*v), *docValue});
    }

    const Json *tasks = json.find("tasks");
    if (!tasks || !tasks->isObject()) {
        return std::unexpected(Error{"log_corrupt", "state tasks invalid"});
    }
    for (const auto &[id, value] : tasks->asObject()) {
        auto task = taskFromJson(id, value);
        if (!task) return std::unexpected(task.error());
        state->tasks.emplace(id, std::move(*task));
    }

    const Json *effects = json.find("effects");
    if (!effects || !effects->isObject()) {
        return std::unexpected(Error{"log_corrupt", "state effects invalid"});
    }
    for (const auto &[key, value] : effects->asObject()) {
        if (!value.isObject()) return std::unexpected(Error{"log_corrupt", "effect not object"});
        auto ekey = readString(value, "key");
        auto cls = readString(value, "class");
        auto kind = readString(value, "kind");
        auto hasIntent = readBool(value, "hasIntent");
        const Json *args = value.find("args");
        if (!ekey || !cls || !kind || !hasIntent || !args || *ekey != key) {
            return std::unexpected(Error{"log_corrupt", "effect fields invalid"});
        }
        EffectRecord effect;
        effect.key = *ekey;
        effect.cls = *cls;
        effect.kind = *kind;
        effect.hasIntent = *hasIntent;
        effect.args = *args;
        if (const Json *intentAt = value.find("intentAt"); intentAt && !intentAt->isNull()) {
            if (!intentAt->isInt() || intentAt->asInt() < 0) {
                return std::unexpected(Error{"log_corrupt", "effect intentAt invalid"});
            }
            effect.intentAt = static_cast<std::uint64_t>(intentAt->asInt());
        }
        if (const Json *result = value.find("result"); result && !result->isNull()) {
            if (!result->isObject()) {
                return std::unexpected(Error{"log_corrupt", "effect result invalid"});
            }
            auto ok = readBool(*result, "ok");
            const Json *rvalue = result->find("value");
            auto rerror = readString(*result, "error");
            auto uncertain = readBool(*result, "uncertain");
            auto at = readInt(*result, "at");
            if (!ok || !rvalue || !rerror || !uncertain || !at || *at < 0) {
                return std::unexpected(Error{"log_corrupt", "effect result fields invalid"});
            }
            EffectResult er;
            er.ok = *ok;
            er.value = *rvalue;
            er.error = *rerror;
            er.uncertain = *uncertain;
            er.at = static_cast<std::uint64_t>(*at);
            effect.result = std::move(er);
        }
        state->effects.emplace(key, std::move(effect));
    }

    const Json *signals = json.find("signals");
    if (!signals || !signals->isObject()) {
        return std::unexpected(Error{"log_corrupt", "state signals invalid"});
    }
    for (const auto &[key, value] : signals->asObject()) {
        if (!value.isObject()) return std::unexpected(Error{"log_corrupt", "signal not object"});
        auto skey = readString(value, "key");
        auto name = readString(value, "name");
        auto version = readInt(value, "version");
        auto seqValue = readInt(value, "seq");
        const Json *svalue = value.find("value");
        if (!skey || !name || !version || !seqValue || *version <= 0 || *seqValue < 0 || !svalue ||
            *skey != key) {
            return std::unexpected(Error{"log_corrupt", "signal fields invalid"});
        }
        state->signals.emplace(key, SignalRecord{*skey, *name, *version, *svalue,
                                                 static_cast<std::uint64_t>(*seqValue)});
    }

    const Json *recipes = json.find("recipes");
    if (!recipes || !recipes->isObject()) {
        return std::unexpected(Error{"log_corrupt", "state recipes invalid"});
    }
    for (const auto &[id, value] : recipes->asObject()) {
        if (!value.isObject()) return std::unexpected(Error{"log_corrupt", "recipe not object"});
        RecipeRecord recipe;
        auto rid = readString(value, "id");
        auto rseq = readInt(value, "seq");
        auto model = readString(value, "model");
        auto provider = readString(value, "provider");
        auto wire = readString(value, "wire");
        auto effort = readString(value, "effort");
        auto bodyHash = readString(value, "bodyHash");
        auto url = readString(value, "url");
        const Json *sections = value.find("sections");
        const Json *tools = value.find("tools");
        const Json *toolDeltas = value.find("toolDeltas");
        const Json *cacheBreakpoints = value.find("cacheBreakpoints");
        const Json *registry = value.find("registrySnapshot");
        const Json *headers = value.find("headers");
        if (!rid || !rseq || !model || !provider || !wire || !effort || !bodyHash || !url ||
            !sections || !tools || !toolDeltas || !cacheBreakpoints || !registry || !headers ||
            *rid != id || *rseq < 0) {
            return std::unexpected(Error{"log_corrupt", "recipe fields invalid"});
        }
        recipe.id = *rid;
        recipe.seq = static_cast<std::uint64_t>(*rseq);
        recipe.model = *model;
        recipe.provider = *provider;
        recipe.wire = *wire;
        recipe.effort = *effort;
        recipe.sections = *sections;
        recipe.tools = *tools;
        recipe.toolDeltas = *toolDeltas;
        recipe.cacheBreakpoints = *cacheBreakpoints;
        if (const Json *ch = value.find("contextHead"); ch && !ch->isNull()) {
            if (!ch->isString()) {
                return std::unexpected(Error{"log_corrupt", "recipe contextHead invalid"});
            }
            recipe.contextHead = ch->asString();
        }
        recipe.registrySnapshot = *registry;
        recipe.bodyHash = *bodyHash;
        recipe.url = *url;
        recipe.headers = *headers;
        state->recipes.emplace(id, std::move(recipe));
    }

    const Json *counters = json.find("counters");
    if (!counters || !counters->isObject()) {
        return std::unexpected(Error{"log_corrupt", "state counters invalid"});
    }
    for (const auto &[name, value] : counters->asObject()) {
        if (!value.isInt()) return std::unexpected(Error{"log_corrupt", "counter not int"});
        state->counters.emplace(name, value.asInt());
    }
    return {};
}

std::expected<void, Error> parseSeqField(const Json &json, SessionState *state) {
    auto seq = readInt(json, "seq");
    if (!seq || *seq < 0) return std::unexpected(Error{"log_corrupt", "state seq invalid"});
    state->seq = static_cast<std::uint64_t>(*seq);
    return {};
}

}  // namespace

Json entriesStateToJson(const SessionState &state) {
    Json::Object root;
    appendEntriesFields(root, state);
    return Json(std::move(root));
}

Json mutableStateToJson(const SessionState &state) {
    Json::Object root{{"seq", Json(static_cast<std::int64_t>(state.seq))}};
    appendMutableFields(root, state);
    return Json(std::move(root));
}

Json stateToJson(const SessionState &state) {
    Json::Object root{{"seq", Json(static_cast<std::int64_t>(state.seq))}};
    appendEntriesFields(root, state);
    appendMutableFields(root, state);
    return Json(std::move(root));
}

std::string canonicalState(const SessionState &state) { return canonical(stateToJson(state)); }

std::string stateHash(const SessionState &state) { return xxh3_hex(canonicalState(state)); }

std::string entriesStateHash(const SessionState &state) {
    return xxh3_hex(canonical(entriesStateToJson(state)));
}

std::string mutableStateHash(const SessionState &state) {
    return xxh3_hex(canonical(mutableStateToJson(state)));
}

std::expected<SessionState, Error> stateFromJson(const Json &json) {
    if (!json.isObject()) return std::unexpected(Error{"log_corrupt", "state not object"});
    SessionState state;
    if (auto seq = parseSeqField(json, &state); !seq) return std::unexpected(seq.error());
    if (auto entries = parseEntriesFields(json, &state); !entries) {
        return std::unexpected(entries.error());
    }
    if (auto mutableFields = parseMutableFields(json, &state); !mutableFields) {
        return std::unexpected(mutableFields.error());
    }
    return state;
}

std::expected<SessionState, Error> mutableStateFromJson(const Json &json) {
    if (!json.isObject()) return std::unexpected(Error{"log_corrupt", "state not object"});
    SessionState state;
    if (auto seq = parseSeqField(json, &state); !seq) return std::unexpected(seq.error());
    if (auto mutableFields = parseMutableFields(json, &state); !mutableFields) {
        return std::unexpected(mutableFields.error());
    }
    return state;
}

std::expected<SessionState, Error> entriesStateFromJson(const Json &json) {
    if (!json.isObject()) return std::unexpected(Error{"log_corrupt", "state not object"});
    SessionState state;
    if (auto entries = parseEntriesFields(json, &state); !entries) {
        return std::unexpected(entries.error());
    }
    return state;
}

std::expected<SessionState, Error> deserializeState(std::string_view text) {
    auto parsed = parseJson(text);
    if (!parsed) return std::unexpected(Error{"log_corrupt", "state JSON invalid"});
    return stateFromJson(*parsed);
}

}  // namespace thinking::kernel
