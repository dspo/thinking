#include "runtime/js/registry.h"

#include <set>
#include <string>
#include <utility>

#include "kernel/common/json.h"
#include "kernel/signal/sha256.h"

namespace thinking::runtime {

namespace {

using kernel::Error;
using kernel::Json;

std::string taskKey(std::string_view name, std::string_view version) {
    return std::string(name) + "@" + std::string(version);
}

}  // namespace

std::expected<Registry, Error> Registry::fromExtensions(std::vector<ExtensionMeta> extensions) {
    Registry registry;
    std::set<std::string> extensionNames;
    std::set<std::string> taskKeys;
    std::set<std::string> toolNames;
    std::set<std::string> sectionNames;
    std::set<std::string> signalKeys;
    std::set<std::string> commandNames;
    std::set<std::string> documentNames;

    for (auto &extension : extensions) {
        const auto existing = extensionNames.find(extension.name);
        if (existing != extensionNames.end()) {
            const ExtensionMeta *previous = registry.find(extension.name);
            if (previous != nullptr && previous->version == extension.version &&
                previous->sha256 == extension.sha256) {
                continue;
            }
            return std::unexpected(
                Error{"duplicate_extension_def", "duplicate extension " + extension.name});
        }
        extensionNames.insert(extension.name);
        for (const auto &task : extension.definition.tasks) {
            const std::string key = taskKey(task.name, task.version);
            if (!taskKeys.insert(key).second) {
                return std::unexpected(Error{"duplicate_extension_def", "duplicate task " + key});
            }
        }
        for (const auto &tool : extension.definition.tools) {
            if (!toolNames.insert(tool.name).second) {
                return std::unexpected(
                    Error{"duplicate_extension_def", "duplicate tool " + tool.name});
            }
        }
        for (const auto &section : extension.definition.sections) {
            if (!sectionNames.insert(section.name).second) {
                return std::unexpected(
                    Error{"duplicate_extension_def", "duplicate section " + section.name});
            }
        }
        for (const auto &signal : extension.definition.signals) {
            const std::string key = signal.name + "@" + std::to_string(signal.version);
            if (!signalKeys.insert(key).second) {
                return std::unexpected(Error{"duplicate_extension_def", "duplicate signal " + key});
            }
        }
        for (const auto &command : extension.definition.commands) {
            if (!commandNames.insert(command.name).second) {
                return std::unexpected(
                    Error{"duplicate_extension_def", "duplicate command " + command.name});
            }
        }
        for (const auto &document : extension.definition.documents) {
            if (!documentNames.insert(document.name).second) {
                return std::unexpected(
                    Error{"duplicate_extension_def", "duplicate document " + document.name});
            }
        }
        registry.m_extensions.push_back(std::move(extension));
    }
    return registry;
}

const ExtensionMeta *Registry::find(std::string_view name) const {
    for (const auto &extension : m_extensions) {
        if (extension.name == name) return &extension;
    }
    return nullptr;
}

const TaskDefMeta *Registry::findTask(std::string_view name, std::string_view version) const {
    for (const auto &extension : m_extensions) {
        for (const auto &task : extension.definition.tasks) {
            if (task.name == name && (version.empty() || task.version == version)) return &task;
        }
    }
    return nullptr;
}

const ToolDefMeta *Registry::findTool(std::string_view name) const {
    for (const auto &extension : m_extensions) {
        for (const auto &tool : extension.definition.tools) {
            if (tool.name == name) return &tool;
        }
    }
    return nullptr;
}

const SectionDefMeta *Registry::findSection(std::string_view name) const {
    for (const auto &extension : m_extensions) {
        for (const auto &section : extension.definition.sections) {
            if (section.name == name) return &section;
        }
    }
    return nullptr;
}

const CommandDefMeta *Registry::findCommand(std::string_view name) const {
    for (const auto &extension : m_extensions) {
        for (const auto &command : extension.definition.commands) {
            if (command.name == name) return &command;
        }
    }
    return nullptr;
}

std::vector<WrapDefMeta> Registry::wrapsFor(std::string_view target, std::string_view hook) const {
    std::vector<WrapDefMeta> result;
    for (const auto &extension : m_extensions) {
        for (const auto &wrap : extension.definition.wraps) {
            if (wrap.target == target && wrap.hook == hook) result.push_back(wrap);
        }
    }
    return result;
}

Json Registry::snapshot() const {
    Json::Array entries;
    entries.reserve(m_extensions.size());
    for (const auto &extension : m_extensions) {
        entries.emplace_back(kernel::objectOf({{"name", Json(extension.name)},
                                               {"version", Json(extension.version)},
                                               {"hash", Json(extension.sha256)}}));
    }
    return Json(std::move(entries));
}

std::string Registry::hash() const { return kernel::sha256Hex(kernel::canonical(snapshot())); }

std::vector<std::pair<std::string, std::string>> Registry::missingFor(const Json &requested) const {
    std::vector<std::pair<std::string, std::string>> missing;
    if (!requested.isArray()) return missing;
    for (const auto &item : requested.asArray()) {
        std::string name;
        std::string version;
        if (item.isString()) {
            name = item.asString();
        } else if (item.isObject()) {
            if (const Json *nameField = item.find("name"); nameField && nameField->isString()) {
                name = nameField->asString();
            }
            if (const Json *versionField = item.find("version");
                versionField && versionField->isString()) {
                version = versionField->asString();
            }
        }
        const ExtensionMeta *extension = find(name);
        if (extension == nullptr || (!version.empty() && extension->version != version)) {
            missing.emplace_back(name, version);
        }
    }
    return missing;
}

std::expected<Json, Error> Registry::resolveExtensions(const Json &requested) const {
    if (requested.isNull()) return Json::array();
    if (!requested.isArray()) {
        return std::unexpected(Error{"invalid_args", "extensions must be an array"});
    }
    Json::Array resolved;
    std::set<std::string> seen;
    for (const auto &item : requested.asArray()) {
        std::string name;
        std::string version;
        if (item.isString()) {
            name = item.asString();
        } else if (item.isObject()) {
            if (const Json *nameField = item.find("name"); nameField && nameField->isString()) {
                name = nameField->asString();
            }
            if (const Json *versionField = item.find("version");
                versionField && versionField->isString()) {
                version = versionField->asString();
            }
        } else {
            return std::unexpected(Error{"invalid_args", "invalid extension requirement"});
        }
        if (name.empty()) {
            return std::unexpected(Error{"invalid_args", "extension requirement missing name"});
        }
        const ExtensionMeta *extension = find(name);
        if (extension == nullptr) {
            return std::unexpected(Error{"extension_missing", "extension not loaded: " + name});
        }
        if (!version.empty() && extension->version != version) {
            std::string message = "extension ";
            message.append(name);
            message.append(" version mismatch: want ");
            message.append(version);
            message.append(" got ");
            message.append(extension->version);
            return std::unexpected(Error{"definition_version_mismatch", std::move(message)});
        }
        if (!seen.insert(name).second) continue;
        resolved.emplace_back(kernel::objectOf(
            {{"name", Json(extension->name)}, {"version", Json(extension->version)}}));
    }
    return Json(std::move(resolved));
}

}  // namespace thinking::runtime
