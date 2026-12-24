#include "runtime/effect/fs_provider.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "runtime/effect/fence.h"
#include "runtime/textfile/fs_ops.h"
#include "runtime/textfile/hashline.h"

namespace thinking::runtime {

namespace {

std::string base64Encode(const std::vector<std::uint8_t> &bytes) {
    static constexpr std::array<char, 64> kTable = {
        'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P',
        'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', 'a', 'b', 'c', 'd', 'e', 'f',
        'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v',
        'w', 'x', 'y', 'z', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '+', '/'};
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t b0 = bytes[i];
        const std::uint32_t b1 = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        const std::uint32_t b2 = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const std::uint32_t triple = (b0 << 16U) | (b1 << 8U) | b2;
        out.push_back(kTable[(triple >> 18U) & 0x3FU]);
        out.push_back(kTable[(triple >> 12U) & 0x3FU]);
        out.push_back(i + 1 < bytes.size() ? kTable[(triple >> 6U) & 0x3FU] : '=');
        out.push_back(i + 2 < bytes.size() ? kTable[triple & 0x3FU] : '=');
    }
    return out;
}

std::string mimeOf(const std::string &path) {
    std::string ext = std::filesystem::path(path).extension().string();
    std::ranges::transform(ext, ext.begin(), [](char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    if (ext == ".json") return "application/json";
    if (ext == ".txt" || ext == ".md") return "text/plain";
    return "application/octet-stream";
}

std::expected<std::string, kernel::Error> argPath(const kernel::Json &args,
                                                  const EffectContext &ctx) {
    const kernel::Json *path = args.find("path");
    if (!path || !path->isString()) {
        return std::unexpected(kernel::Error{"fs_error", "path required"});
    }
    return resolvePath(path->asString(), ctx.cwd);
}

std::int64_t intArg(const kernel::Json &args, std::string_view key, std::int64_t fallback) {
    const kernel::Json *value = args.find(key);
    return value && value->isInt() ? value->asInt() : fallback;
}

kernel::Json fileInfoJson(const thinking::fs::FileInfo &info) {
    return kernel::objectOf({{"size", kernel::Json(static_cast<std::int64_t>(info.size))},
                             {"mtimeMs", kernel::Json(info.mtime_ms)},
                             {"isDir", kernel::Json(info.is_dir)},
                             {"isFile", kernel::Json(info.is_file)}});
}

std::expected<kernel::Json, kernel::Error> handleEdit(const kernel::Json &args,
                                                      const EffectContext &ctx) {
    const kernel::Json *patch = args.find("patch");
    if (!patch || !patch->isString()) {
        return std::unexpected(kernel::Error{"fs_error", "patch required"});
    }
    std::vector<std::string> roots;
    const bool sandbox = ctx.accessMode == "sandbox";
    if (sandbox) {
        for (const auto &root : ctx.writableRoots) roots.push_back(canonicalForFence(root));
    }
    auto result = thinking::edit::EditPatch(patch->asString(), sandbox ? &roots : nullptr);
    if (!result) {
        const std::string &message = result.error();
        if (message.contains("sandbox") || message.contains("denied")) {
            return std::unexpected(kernel::Error{"fence_denied", message});
        }
        return std::unexpected(kernel::Error{"fs_error", message});
    }
    kernel::Json::Array files;
    for (const auto &file : result->files) {
        files.emplace_back(kernel::objectOf({{"path", kernel::Json(file.path)},
                                             {"tag", kernel::Json(file.tag)},
                                             {"text", kernel::Json(file.text)},
                                             {"changed", kernel::Json(file.changed)}}));
    }
    return kernel::objectOf(
        {{"files", kernel::Json(std::move(files))}, {"text", kernel::Json(result->text)}});
}

}  // namespace

std::expected<kernel::Json, kernel::Error> FsProvider::perform(const std::string &kind,
                                                               const kernel::Json &args,
                                                               const EffectContext &ctx) const {
    if (kind == "fs.absolutePath") {
        const kernel::Json *path = args.find("path");
        if (!path || !path->isString()) {
            return std::unexpected(kernel::Error{"fs_error", "path required"});
        }
        auto resolved = resolvePath(path->asString(), ctx.cwd);
        if (!resolved) return std::unexpected(resolved.error());
        return kernel::objectOf({{"abs", kernel::Json(*resolved)}});
    }
    if (kind == "fs.edit") return handleEdit(args, ctx);

    auto path = argPath(args, ctx);
    if (!path) return std::unexpected(path.error());

    if (kind == "fs.read") {
        const bool withTag = args.find("withTag") != nullptr &&
                             args.find("withTag")->isBool() &&
                             args.find("withTag")->asBool();
        if (withTag) {
            auto tagged = thinking::fs::ReadFileTagged(*path, intArg(args, "offset", 0),
                                                       intArg(args, "limit", 0));
            if (!tagged) return std::unexpected(kernel::Error{"fs_error", tagged.error()});
            if (auto *store = thinking::edit::SnapshotStore::Active(); store != nullptr) {
                (void)store->RecordText(*path, tagged->normalized_text, {});
            }
            return kernel::objectOf(
                {{"content", kernel::Json(tagged->content)},
                 {"tag", kernel::Json(tagged->tag)},
                 {"totalLines", kernel::Json(static_cast<std::int64_t>(tagged->total_lines))}});
        }
        const std::int64_t offset = intArg(args, "offset", 0);
        const std::int64_t limit = intArg(args, "limit", 0);
        auto content = thinking::fs::ReadFile(*path, offset, limit);
        if (!content) return std::unexpected(kernel::Error{"fs_error", content.error()});
        if (offset <= 0 && limit <= 0) {
            if (auto *store = thinking::edit::SnapshotStore::Active(); store != nullptr) {
                (void)store->RecordText(*path, *content, {});
            }
        }
        return kernel::objectOf({{"content", kernel::Json(*content)}});
    }
    if (kind == "fs.readBytes") {
        const std::int64_t maxBytes =
            intArg(args, "maxBytes", static_cast<std::int64_t>(thinking::fs::kDefaultMaxReadBytes));
        if (maxBytes <= 0) return std::unexpected(kernel::Error{"fs_error", "invalid maxBytes"});
        auto bytes = thinking::fs::ReadBytes(*path, static_cast<std::size_t>(maxBytes));
        if (!bytes) return std::unexpected(kernel::Error{"fs_error", bytes.error()});
        return kernel::objectOf({{"dataBase64", kernel::Json(base64Encode(*bytes))},
                                 {"mimeType", kernel::Json(mimeOf(*path))}});
    }
    if (kind == "fs.write") {
        auto fence = enforceWriteFence(ctx, *path);
        if (!fence) return std::unexpected(fence.error());
        const kernel::Json *content = args.find("content");
        if (!content || !content->isString()) {
            return std::unexpected(kernel::Error{"fs_error", "content required"});
        }
        auto written = thinking::fs::WriteFile(*path, content->asString());
        if (!written) return std::unexpected(kernel::Error{"fs_error", written.error()});
        if (auto *store = thinking::edit::SnapshotStore::Active(); store != nullptr) {
            (void)store->RecordWritten(*path, content->asString());
        }
        return kernel::objectOf(
            {{"bytes", kernel::Json(static_cast<std::int64_t>(content->asString().size()))}});
    }
    if (kind == "fs.listDir") {
        auto entries = thinking::fs::ListDir(*path);
        if (!entries) return std::unexpected(kernel::Error{"fs_error", entries.error()});
        kernel::Json::Array array;
        for (const auto &entry : *entries) {
            kernel::Json::Object obj{
                {"name", kernel::Json(entry.name)},
                {"size", kernel::Json(static_cast<std::int64_t>(entry.info.size))},
                {"mtimeMs", kernel::Json(entry.info.mtime_ms)},
                {"isDir", kernel::Json(entry.info.is_dir)},
                {"isFile", kernel::Json(entry.info.is_file)}};
            array.emplace_back(std::move(obj));
        }
        return kernel::objectOf({{"entries", kernel::Json(std::move(array))}});
    }
    if (kind == "fs.fileInfo") {
        auto info = thinking::fs::FileInfoOf(*path);
        if (!info) return std::unexpected(kernel::Error{"fs_error", info.error()});
        return fileInfoJson(*info);
    }
    if (kind == "fs.exists") {
        auto exists = thinking::fs::Exists(*path);
        if (!exists) return std::unexpected(kernel::Error{"fs_error", exists.error()});
        return kernel::objectOf({{"exists", kernel::Json(*exists)}});
    }
    if (kind == "fs.createDir") {
        auto fence = enforceWriteFence(ctx, *path);
        if (!fence) return std::unexpected(fence.error());
        auto created = thinking::fs::CreateDir(*path);
        if (!created) return std::unexpected(kernel::Error{"fs_error", created.error()});
        return kernel::objectOf({{"created", kernel::Json(*created)}});
    }
    if (kind == "fs.remove") {
        auto fence = enforceWriteFence(ctx, *path);
        if (!fence) return std::unexpected(fence.error());
        auto removed = thinking::fs::Remove(*path);
        if (!removed) return std::unexpected(kernel::Error{"fs_error", removed.error()});
        return kernel::Json::object();
    }
    return std::unexpected(kernel::Error{"unsupported_effect", "unknown fs effect kind " + kind});
}

}  // namespace thinking::runtime
