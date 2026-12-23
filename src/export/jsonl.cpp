#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel/common/json.h"
#include "kernel/state/fold.h"
#include "kernel/view/messages.h"
#include "thinking/export.h"

namespace thinking {

namespace {

using kernel::Json;

Json jsonLine(std::string kind, std::int64_t seq, Json::Object fields) {
    fields.emplace("v", Json(1));
    fields.emplace("kind", Json(std::move(kind)));
    fields.emplace("seq", Json(seq));
    return Json(std::move(fields));
}

}  // namespace

std::expected<std::string, kernel::Error> exportJsonl(const kernel::SessionState &state,
                                                      std::string_view sessionId) {
    std::string out;
    auto append = [&out](Json line) {
        out += kernel::canonical(line);
        out.push_back('\n');
    };
    const Json full = kernel::stateToJson(state);
    const Json *meta = nullptr;
    if (const auto it = state.docs.find("meta"); it != state.docs.end()) {
        meta = &it->second.value;
    }
    std::string title;
    if (meta != nullptr && meta->isObject()) {
        if (const Json *value = meta->find("title"); value != nullptr && value->isString()) {
            title = value->asString();
        }
    }
    append(jsonLine("session", static_cast<std::int64_t>(state.seq),
                    Json::Object{{"sessionId", Json(std::string(sessionId))},
                                 {"title", Json(title)},
                                 {"head", state.head ? Json(*state.head) : Json(nullptr)}}));

    for (const auto &id : state.entryOrder) {
        const auto it = state.entries.find(id);
        if (it == state.entries.end()) continue;
        const kernel::Entry &entry = it->second;
        Json::Object fields{
            {"id", Json(entry.id)},
            {"entryKind", Json(entry.kind)},
            {"parentId", entry.parentId ? Json(*entry.parentId) : Json(nullptr)},
            {"body", entry.body},
        };
        append(jsonLine("entry", static_cast<std::int64_t>(entry.seq), std::move(fields)));
    }
    for (const auto &[name, doc] : state.docs) {
        append(jsonLine(
            "doc", static_cast<std::int64_t>(state.seq),
            Json::Object{{"name", Json(name)}, {"docV", Json(doc.v)}, {"value", doc.value}}));
    }
    const Json *tasks = full.find("tasks");
    for (const auto &[id, task] : state.tasks) {
        (void)id;
        const Json *taskJson =
            tasks != nullptr && tasks->isObject() ? tasks->find(task.id) : nullptr;
        append(jsonLine(
            "task", static_cast<std::int64_t>(task.createdAt),
            Json::Object{
                {"id", Json(task.id)},
                {"task", taskJson != nullptr ? *taskJson : Json(kernel::taskViewJson(task))}}));
    }
    const Json *effects = full.find("effects");
    for (const auto &[key, effect] : state.effects) {
        (void)effect;
        const Json *effectJson =
            effects != nullptr && effects->isObject() ? effects->find(key) : nullptr;
        std::int64_t seq = 0;
        if (const auto it = state.effects.find(key); it != state.effects.end()) {
            if (it->second.result)
                seq = static_cast<std::int64_t>(it->second.result->at);
            else if (it->second.hasIntent)
                seq = static_cast<std::int64_t>(it->second.intentAt);
        }
        append(jsonLine(
            "effect", seq,
            Json::Object{{"key", Json(key)},
                         {"effect", effectJson != nullptr ? *effectJson : Json::object()}}));
    }
    const Json *signals = full.find("signals");
    for (const auto &[key, signal] : state.signals) {
        (void)signal;
        const Json *signalJson =
            signals != nullptr && signals->isObject() ? signals->find(key) : nullptr;
        append(jsonLine(
            "signal", static_cast<std::int64_t>(state.signals.at(key).seq),
            Json::Object{{"key", Json(key)},
                         {"signal", signalJson != nullptr ? *signalJson : Json::object()}}));
    }
    const Json *recipes = full.find("recipes");
    for (const auto &[id, recipe] : state.recipes) {
        const Json *recipeJson =
            recipes != nullptr && recipes->isObject() ? recipes->find(id) : nullptr;
        append(jsonLine(
            "recipe", static_cast<std::int64_t>(recipe.seq),
            Json::Object{{"id", Json(id)},
                         {"recipe", recipeJson != nullptr ? *recipeJson : Json::object()}}));
    }
    for (const auto &[name, value] : state.counters) {
        append(jsonLine("counter", static_cast<std::int64_t>(state.seq),
                        Json::Object{{"name", Json(name)}, {"value", Json(value)}}));
    }
    return out;
}

std::expected<std::string, kernel::Error> exportTranscript(const kernel::SessionState &state,
                                                           std::string_view sessionId,
                                                           ExportFormat format) {
    if (format == ExportFormat::Markdown) return exportMarkdown(state, sessionId);
    return exportJsonl(state, sessionId);
}

}  // namespace thinking
