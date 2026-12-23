#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/signal/sha256.h"
#include "runtime/js/registry.h"

namespace thinking::runtime {

namespace {

using kernel::Error;
using kernel::Json;

std::string toLower(std::string text) {
    for (char &c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

bool isHex64(const std::string &text) {
    if (text.size() != 64) return false;
    return std::ranges::all_of(text, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

std::string pathString(const std::filesystem::path &path) {
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(path, ec);
    if (!ec) return canonical.string();
    return path.string();
}

std::expected<ExtensionMeta, Error> loadSingleBundle(const std::filesystem::path &bundlePath,
                                                     const js::JsLimits &limits) {
    auto source = kernel::readWholeFile(bundlePath.string());
    if (!source) {
        return std::unexpected(
            Error{"bundle_load_error", "cannot read bundle " + bundlePath.string()});
    }
    auto definition = extractBundleDefinition(*source, limits);
    if (!definition) return std::unexpected(definition.error());
    ExtensionMeta meta;
    meta.name = definition->name;
    meta.version = definition->version;
    meta.sha256 = kernel::sha256Hex(*source);
    meta.bundlePath = pathString(bundlePath);
    meta.source = std::move(*source);
    meta.definition = std::move(*definition);
    return meta;
}

std::expected<ExtensionMeta, Error> loadManifestEntry(const Json &entry,
                                                      const std::filesystem::path &baseDir,
                                                      const js::JsLimits &limits) {
    if (!entry.isObject()) {
        return std::unexpected(Error{"bundle_load_error", "manifest entry not object"});
    }
    const Json *nameField = entry.find("name");
    const Json *versionField = entry.find("version");
    const Json *shaField = entry.find("sha256");
    const Json *fileField = entry.find("file");
    if (nameField == nullptr || !nameField->isString() || versionField == nullptr ||
        !versionField->isString() || shaField == nullptr || !shaField->isString() ||
        fileField == nullptr || !fileField->isString()) {
        return std::unexpected(Error{"bundle_load_error", "manifest entry missing fields"});
    }
    const std::string &expectedName = nameField->asString();
    const std::string &expectedVersion = versionField->asString();
    const std::string &expectedSha = toLower(shaField->asString());
    if (!isHex64(expectedSha)) {
        return std::unexpected(Error{"bundle_load_error", "manifest sha256 invalid"});
    }
    std::filesystem::path bundlePath = fileField->asString();
    if (bundlePath.is_relative()) bundlePath = baseDir / bundlePath;
    auto meta = loadSingleBundle(bundlePath, limits);
    if (!meta) return std::unexpected(meta.error());
    if (meta->name != expectedName || meta->version != expectedVersion) {
        return std::unexpected(
            Error{"bundle_load_error", "manifest name/version mismatch for " + expectedName});
    }
    if (meta->sha256 != expectedSha) {
        return std::unexpected(
            Error{"bundle_load_error", "manifest sha256 mismatch for " + expectedName});
    }
    return meta;
}

std::expected<void, Error> loadManifestFile(const std::filesystem::path &manifestPath,
                                            const js::JsLimits &limits,
                                            std::vector<ExtensionMeta> &out) {
    auto text = kernel::readWholeFile(manifestPath.string());
    if (!text) {
        return std::unexpected(
            Error{"bundle_load_error", "cannot read manifest " + manifestPath.string()});
    }
    auto parsed = kernel::parseJson(*text);
    if (!parsed) return std::unexpected(Error{"bundle_load_error", "invalid manifest JSON"});
    if (!parsed->isArray()) {
        return std::unexpected(Error{"bundle_load_error", "manifest must be an array"});
    }
    const auto baseDir = manifestPath.parent_path();
    for (const auto &entry : parsed->asArray()) {
        auto meta = loadManifestEntry(entry, baseDir, limits);
        if (!meta) return std::unexpected(meta.error());
        out.push_back(std::move(*meta));
    }
    return {};
}

std::expected<void, Error> loadSourcePath(const std::string &path, const js::JsLimits &limits,
                                          std::vector<ExtensionMeta> &out) {
    std::filesystem::path source(path);
    std::error_code ec;
    if (!std::filesystem::exists(source, ec)) {
        return std::unexpected(Error{"bundle_load_error", "path not found: " + path});
    }
    if (std::filesystem::is_regular_file(source, ec)) {
        if (toLower(source.extension().string()) == ".json") {
            return loadManifestFile(source, limits, out);
        }
        auto meta = loadSingleBundle(source, limits);
        if (!meta) return std::unexpected(meta.error());
        out.push_back(std::move(*meta));
        return {};
    }
    if (!std::filesystem::is_directory(source, ec)) {
        return std::unexpected(Error{"bundle_load_error", "unsupported source path: " + path});
    }
    const std::filesystem::path candidates[] = {
        source / "dist" / "manifest.json",
        source / "manifest.json",
    };
    for (const auto &candidate : candidates) {
        if (std::filesystem::is_regular_file(candidate, ec)) {
            return loadManifestFile(candidate, limits, out);
        }
    }
    return std::unexpected(Error{"bundle_load_error", "manifest not found under " + path});
}

}  // namespace

std::expected<Registry, Error> loadRegistry(const RegistryLoadOptions &options) {
    std::vector<ExtensionMeta> extensions;
    if (options.extensionsDir.empty() && options.builtinsBundlePath.empty()) {
#ifdef THINKING_DEFAULT_BUILTINS_MANIFEST
        std::error_code ec;
        const std::filesystem::path defaultManifest = THINKING_DEFAULT_BUILTINS_MANIFEST;
        if (std::filesystem::is_regular_file(defaultManifest, ec)) {
            auto loaded = loadManifestFile(defaultManifest, options.limits, extensions);
            if (!loaded) return std::unexpected(loaded.error());
        }
#endif
        return Registry::fromExtensions(std::move(extensions));
    }
    if (!options.extensionsDir.empty()) {
        auto loaded = loadSourcePath(options.extensionsDir, options.limits, extensions);
        if (!loaded) return std::unexpected(loaded.error());
    }
    if (!options.builtinsBundlePath.empty()) {
        auto loaded = loadSourcePath(options.builtinsBundlePath, options.limits, extensions);
        if (!loaded) return std::unexpected(loaded.error());
    }
    return Registry::fromExtensions(std::move(extensions));
}

}  // namespace thinking::runtime
