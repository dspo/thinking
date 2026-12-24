#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "runtime/js/limits.h"

namespace thinking::runtime {

struct TaskDefMeta {
    std::string name;
    std::string version;
    std::vector<std::string> phases;
};

struct ToolDefMeta {
    std::string name;
    std::string description;
    kernel::Json parameters = kernel::Json::object();
    bool hasOutputSchema = false;
    kernel::Json outputSchema;
    std::string replayClass = "pure";
    std::string onUncertain;
    std::vector<std::string> requirements;
    bool readOnly = false;
    bool requiresApproval = false;
};

struct SectionDefMeta {
    std::string name;
    int order = 0;
};

struct WrapDefMeta {
    std::string target;
    std::string hook;
};

struct SignalDefMeta {
    std::string name;
    int version = 1;
    bool hasSchema = false;
    kernel::Json schema;
};

struct CommandDefMeta {
    std::string name;
};

struct DocDefMeta {
    std::string name;
    std::string encoding = "delta";
};

struct BundleDefinition {
    std::string name;
    std::string version;
    std::vector<TaskDefMeta> tasks;
    std::vector<ToolDefMeta> tools;
    std::vector<SectionDefMeta> sections;
    std::vector<WrapDefMeta> wraps;
    std::vector<SignalDefMeta> signals;
    std::vector<CommandDefMeta> commands;
    std::vector<DocDefMeta> documents;
    kernel::Json descriptions = kernel::Json::object();
};

struct ExtensionMeta {
    std::string name;
    std::string version;
    std::string sha256;
    std::string bundlePath;
    std::string source;
    BundleDefinition definition;
};

struct RegistryLoadOptions {
    std::string extensionsDir;
    std::string builtinsBundlePath;
    js::JsLimits limits{};
};

class Registry {
public:
    Registry() = default;

    [[nodiscard]] static std::expected<Registry, kernel::Error> fromExtensions(
        std::vector<ExtensionMeta> extensions);

    [[nodiscard]] const std::vector<ExtensionMeta> &extensions() const { return m_extensions; }
    [[nodiscard]] const ExtensionMeta *find(std::string_view name) const;
    [[nodiscard]] const TaskDefMeta *findTask(std::string_view name,
                                              std::string_view version) const;
    [[nodiscard]] const ToolDefMeta *findTool(std::string_view name) const;
    [[nodiscard]] const SectionDefMeta *findSection(std::string_view name) const;
    [[nodiscard]] const CommandDefMeta *findCommand(std::string_view name) const;
    [[nodiscard]] std::vector<WrapDefMeta> wrapsFor(std::string_view target,
                                                    std::string_view hook) const;

    [[nodiscard]] kernel::Json snapshot() const;
    [[nodiscard]] std::string hash() const;
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> missingFor(
        const kernel::Json &requested) const;
    [[nodiscard]] std::expected<kernel::Json, kernel::Error> resolveExtensions(
        const kernel::Json &requested) const;

private:
    std::vector<ExtensionMeta> m_extensions;
};

[[nodiscard]] std::expected<BundleDefinition, kernel::Error> extractBundleDefinition(
    std::string_view source, const js::JsLimits &limits = {});
[[nodiscard]] std::expected<Registry, kernel::Error> loadRegistry(
    const RegistryLoadOptions &options);

}  // namespace thinking::runtime
