#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include "kernel/common/ids.h"
#include "kernel/common/json.h"
#include "runtime/js/pool.h"
#include "runtime/js/registry.h"

namespace thinking::runtime {

namespace {

using kernel::Error;
using kernel::Json;

bool isLowerName(std::string_view text) {
    if (text.empty() || text[0] < 'a' || text[0] > 'z') return false;
    return std::ranges::all_of(
        text, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

bool isSemver(std::string_view text) {
    int parts = 0;
    std::size_t index = 0;
    while (index < text.size()) {
        const std::size_t start = index;
        while (index < text.size() && text[index] >= '0' && text[index] <= '9') ++index;
        if (index == start) return false;
        ++parts;
        if (index == text.size()) break;
        if (text[index] != '.') return false;
        ++index;
    }
    return parts == 3;
}

bool isDefName(std::string_view text) {
    if (text.empty()) return false;
    return std::ranges::all_of(text, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    });
}

std::expected<std::string, Error> fieldString(const Json &obj, std::string_view field,
                                              std::string_view errorContext) {
    const Json *value = obj.find(field);
    if (value == nullptr || !value->isString() || value->asString().empty()) {
        return std::unexpected(Error{"bundle_load_error",
                                     std::string(errorContext) + " missing " + std::string(field)});
    }
    return value->asString();
}

std::expected<Json::Array, Error> fieldArray(const Json &obj, std::string_view field,
                                             std::string_view errorContext) {
    const Json *value = obj.find(field);
    if (value == nullptr || !value->isArray()) {
        return std::unexpected(Error{"bundle_load_error",
                                     std::string(errorContext) + " missing " + std::string(field)});
    }
    return value->asArray();
}

const Json *fieldValue(const Json &obj, std::string_view field) { return obj.find(field); }

constexpr std::string_view kIntrospectionScript = R"JS(
  const mod = (typeof __thinkingExtension !== "undefined") ? __thinkingExtension : globalThis.__thinkingExtension;
  let def;
  if (mod && typeof mod === "object" && "default" in mod) def = mod.default;
  if (def === undefined) def = globalThis.__thinkingCapturedDefinition;
  if (def === undefined || def === null || typeof def !== "object") {
    throw new Error("bundle did not define ExtensionDefinition");
  }
  const arr = (v) => Array.isArray(v) ? v : [];
  const obj = (v) => (v && typeof v === "object" && !Array.isArray(v)) ? v : {};
  return {
    name: def.name,
    version: def.version,
    tasks: arr(def.tasks).map((t) => ({
      name: t && t.name,
      version: t && t.version,
      phases: Object.keys(obj(t && t.phases))
    })),
    tools: arr(def.tools).map((t) => {
      const replay = obj(t && t.replay);
      return {
        name: t && t.name,
        description: (t && t.description) ?? "",
        parameters: obj(t && t.parameters),
        hasOutputSchema: !!(t && t.outputSchema !== undefined && t.outputSchema !== null),
        outputSchema: (t && t.outputSchema) ?? null,
        replayClass: replay.class ?? "pure",
        onUncertain: replay.onUncertain ?? "",
        requires: arr(t && t.requires).filter((x) => typeof x === "string"),
        readOnly: !!(t && t.readOnly),
        requiresApproval: !!(t && t.requiresApproval)
      };
    }),
    sections: arr(def.sections).map((s) => ({
      name: s && s.name,
      order: typeof (s && s.order) === "number" ? s.order : 0
    })),
    wraps: arr(def.wraps).map((w) => ({
      target: (w && w.target) ?? "generation",
      hook: (w && w.hook) ?? ""
    })),
    signals: arr(def.signals).map((s) => ({
      name: s && s.name,
      version: typeof (s && s.version) === "number" ? s.version : 1,
      hasSchema: !!(s && s.schema !== undefined && s.schema !== null),
      schema: (s && s.schema) ?? null
    })),
    commands: arr(def.commands).map((c) => ({ name: c && c.name })),
    documents: arr(def.documents).map((d) => ({
      name: d && d.name,
      encoding: (d && d.encoding) ?? "delta"
    })),
    descriptions: obj(def.descriptions)
  };
)JS";

std::expected<TaskDefMeta, Error> parseTask(const Json &obj, std::string_view context) {
    auto name = fieldString(obj, "name", context);
    if (!name) return std::unexpected(name.error());
    auto version = fieldString(obj, "version", context);
    if (!version) return std::unexpected(version.error());
    if (!isDefName(*name) || !isSemver(*version)) {
        return std::unexpected(Error{"bundle_load_error", "invalid task name/version"});
    }
    auto phases = fieldArray(obj, "phases", context);
    if (!phases) return std::unexpected(phases.error());
    TaskDefMeta meta;
    meta.name = *name;
    meta.version = *version;
    for (const auto &phase : *phases) {
        if (!phase.isString() || phase.asString().empty()) {
            return std::unexpected(Error{"bundle_load_error", "task phase name invalid"});
        }
        meta.phases.push_back(phase.asString());
    }
    if (meta.phases.empty()) {
        return std::unexpected(Error{"bundle_load_error", "task requires at least one phase"});
    }
    return meta;
}

std::expected<ToolDefMeta, Error> parseTool(const Json &obj, std::string_view context) {
    auto name = fieldString(obj, "name", context);
    if (!name) return std::unexpected(name.error());
    if (!isDefName(*name)) return std::unexpected(Error{"bundle_load_error", "invalid tool name"});
    ToolDefMeta meta;
    meta.name = *name;
    if (const Json *description = fieldValue(obj, "description");
        description != nullptr && description->isString()) {
        meta.description = description->asString();
    }
    if (const Json *parameters = fieldValue(obj, "parameters");
        parameters != nullptr && parameters->isObject()) {
        meta.parameters = *parameters;
    } else {
        return std::unexpected(Error{"bundle_load_error", "tool parameters must be object"});
    }
    const Json *hasSchema = fieldValue(obj, "hasOutputSchema");
    if (hasSchema != nullptr && hasSchema->isBool() && hasSchema->asBool()) {
        const Json *schema = fieldValue(obj, "outputSchema");
        if (schema == nullptr || !schema->isObject()) {
            return std::unexpected(Error{"bundle_load_error", "invalid tool outputSchema"});
        }
        meta.hasOutputSchema = true;
        meta.outputSchema = *schema;
    }
    auto replayClass = fieldString(obj, "replayClass", context);
    if (!replayClass) return std::unexpected(replayClass.error());
    if (*replayClass != "pure" && *replayClass != "idempotent" && *replayClass != "atMostOnce") {
        return std::unexpected(Error{"bundle_load_error", "invalid tool replay class"});
    }
    meta.replayClass = *replayClass;
    if (const Json *onUncertain = fieldValue(obj, "onUncertain");
        onUncertain != nullptr && onUncertain->isString()) {
        const auto &value = onUncertain->asString();
        if (!value.empty() && value != "ask" && value != "retry" && value != "skip") {
            return std::unexpected(Error{"bundle_load_error", "invalid tool onUncertain"});
        }
        meta.onUncertain = value;
    }
    auto required = fieldArray(obj, "requires", context);
    if (!required) return std::unexpected(required.error());
    for (const auto &item : *required) {
        if (!item.isString()) {
            return std::unexpected(Error{"bundle_load_error", "tool requires must be strings"});
        }
        const auto &value = item.asString();
        if (value != "fs.read" && value != "fs.write" && value != "process.exec" &&
            value != "net" && value != "mcp" && value != "granted") {
            return std::unexpected(Error{"bundle_load_error", "unknown tool requirement"});
        }
        meta.requirements.push_back(value);
    }
    if (const Json *readOnly = fieldValue(obj, "readOnly");
        readOnly != nullptr && readOnly->isBool()) {
        meta.readOnly = readOnly->asBool();
    }
    if (const Json *requiresApproval = fieldValue(obj, "requiresApproval");
        requiresApproval != nullptr && requiresApproval->isBool()) {
        meta.requiresApproval = requiresApproval->asBool();
    }
    return meta;
}

std::expected<SectionDefMeta, Error> parseSection(const Json &obj) {
    auto name = fieldString(obj, "name", "section");
    if (!name) return std::unexpected(name.error());
    if (!isDefName(*name))
        return std::unexpected(Error{"bundle_load_error", "invalid section name"});
    SectionDefMeta meta;
    meta.name = *name;
    if (const Json *order = fieldValue(obj, "order"); order != nullptr && order->isInt()) {
        meta.order = static_cast<int>(order->asInt());
    }
    return meta;
}

std::expected<WrapDefMeta, Error> parseWrap(const Json &obj) {
    auto target = fieldString(obj, "target", "wrap");
    if (!target) return std::unexpected(target.error());
    auto hook = fieldString(obj, "hook", "wrap");
    if (!hook) return std::unexpected(hook.error());
    if (*target != "generation" && *target != "tool") {
        return std::unexpected(Error{"bundle_load_error", "invalid wrap target"});
    }
    static constexpr const char *kHooks[] = {
        "beforeRequest", "afterResponse", "onYield",   "afterTools",
        "afterRun",      "beforeTool",    "afterTool",
    };
    bool known = false;
    for (const char *candidate : kHooks) {
        if (*hook == candidate) known = true;
    }
    if (!known) return std::unexpected(Error{"bundle_load_error", "invalid wrap hook"});
    return WrapDefMeta{*target, *hook};
}

std::expected<SignalDefMeta, Error> parseSignal(const Json &obj) {
    auto name = fieldString(obj, "name", "signal");
    if (!name) return std::unexpected(name.error());
    if (!isDefName(*name))
        return std::unexpected(Error{"bundle_load_error", "invalid signal name"});
    SignalDefMeta meta;
    meta.name = *name;
    if (const Json *version = fieldValue(obj, "version");
        version != nullptr && version->isInt() && version->asInt() > 0) {
        meta.version = static_cast<int>(version->asInt());
    }
    const Json *hasSchema = fieldValue(obj, "hasSchema");
    if (hasSchema != nullptr && hasSchema->isBool() && hasSchema->asBool()) {
        const Json *schema = fieldValue(obj, "schema");
        if (schema == nullptr || !schema->isObject()) {
            return std::unexpected(Error{"bundle_load_error", "invalid signal schema"});
        }
        meta.hasSchema = true;
        meta.schema = *schema;
    }
    return meta;
}

}  // namespace

std::expected<BundleDefinition, Error> extractBundleDefinition(std::string_view source,
                                                               const js::JsLimits &limits) {
    std::string script;
    script.reserve(source.size() + kIntrospectionScript.size() + 32);
    script.append("(() => {\n");
    script.append(source);
    script.append("\n");
    script.append(kIntrospectionScript);
    script.append("\n})()");
    js::JsPool pool(limits);
    auto evaluated = pool.eval(script, Json::object(), 0);
    if (!evaluated) {
        return std::unexpected(Error{"bundle_load_error", evaluated.error().message});
    }
    const Json &summary = *evaluated;
    if (!summary.isObject()) {
        return std::unexpected(Error{"bundle_load_error", "bundle summary not object"});
    }
    auto name = fieldString(summary, "name", "extension");
    if (!name) return std::unexpected(name.error());
    auto version = fieldString(summary, "version", "extension");
    if (!version) return std::unexpected(version.error());
    if (!isLowerName(*name) || !isSemver(*version)) {
        return std::unexpected(Error{"bundle_load_error", "invalid extension name/version"});
    }
    BundleDefinition def;
    def.name = *name;
    def.version = *version;
    auto tasks = fieldArray(summary, "tasks", "extension");
    if (!tasks) return std::unexpected(tasks.error());
    for (const auto &item : *tasks) {
        if (!item.isObject()) {
            return std::unexpected(Error{"bundle_load_error", "task definition not object"});
        }
        auto parsed = parseTask(item, "task");
        if (!parsed) return std::unexpected(parsed.error());
        def.tasks.push_back(std::move(*parsed));
    }
    auto tools = fieldArray(summary, "tools", "extension");
    if (!tools) return std::unexpected(tools.error());
    for (const auto &item : *tools) {
        if (!item.isObject()) {
            return std::unexpected(Error{"bundle_load_error", "tool definition not object"});
        }
        auto parsed = parseTool(item, "tool");
        if (!parsed) return std::unexpected(parsed.error());
        def.tools.push_back(std::move(*parsed));
    }
    auto sections = fieldArray(summary, "sections", "extension");
    if (!sections) return std::unexpected(sections.error());
    for (const auto &item : *sections) {
        if (!item.isObject()) {
            return std::unexpected(Error{"bundle_load_error", "section definition not object"});
        }
        auto parsed = parseSection(item);
        if (!parsed) return std::unexpected(parsed.error());
        def.sections.push_back(std::move(*parsed));
    }
    auto wraps = fieldArray(summary, "wraps", "extension");
    if (!wraps) return std::unexpected(wraps.error());
    for (const auto &item : *wraps) {
        if (!item.isObject()) {
            return std::unexpected(Error{"bundle_load_error", "wrap definition not object"});
        }
        auto parsed = parseWrap(item);
        if (!parsed) return std::unexpected(parsed.error());
        def.wraps.push_back(std::move(*parsed));
    }
    auto signals = fieldArray(summary, "signals", "extension");
    if (!signals) return std::unexpected(signals.error());
    for (const auto &item : *signals) {
        if (!item.isObject()) {
            return std::unexpected(Error{"bundle_load_error", "signal definition not object"});
        }
        auto parsed = parseSignal(item);
        if (!parsed) return std::unexpected(parsed.error());
        def.signals.push_back(std::move(*parsed));
    }
    auto commands = fieldArray(summary, "commands", "extension");
    if (!commands) return std::unexpected(commands.error());
    for (const auto &item : *commands) {
        if (!item.isObject()) {
            return std::unexpected(Error{"bundle_load_error", "command definition not object"});
        }
        auto commandName = fieldString(item, "name", "command");
        if (!commandName) return std::unexpected(commandName.error());
        if (!isDefName(*commandName)) {
            return std::unexpected(Error{"bundle_load_error", "invalid command name"});
        }
        def.commands.push_back(CommandDefMeta{*commandName});
    }
    auto documents = fieldArray(summary, "documents", "extension");
    if (!documents) return std::unexpected(documents.error());
    for (const auto &item : *documents) {
        if (!item.isObject()) {
            return std::unexpected(Error{"bundle_load_error", "document definition not object"});
        }
        auto docName = fieldString(item, "name", "document");
        if (!docName) return std::unexpected(docName.error());
        if (!kernel::isValidDocName(*docName) || !docName->starts_with("x.")) {
            return std::unexpected(Error{"bundle_load_error", "invalid extension document name"});
        }
        auto encoding = fieldString(item, "encoding", "document");
        if (!encoding) return std::unexpected(encoding.error());
        if (*encoding != "full" && *encoding != "delta") {
            return std::unexpected(Error{"bundle_load_error", "invalid document encoding"});
        }
        def.documents.push_back(DocDefMeta{*docName, *encoding});
    }
    if (const Json *descriptions = fieldValue(summary, "descriptions");
        descriptions != nullptr && descriptions->isObject()) {
        def.descriptions = *descriptions;
    }
    return def;
}

}  // namespace thinking::runtime
