#include "kernel/log/blob.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "kernel/common/hash.h"
#include "kernel/common/io.h"

namespace thinking::kernel {

namespace {

std::size_t scalarSize(std::string_view text) { return text.size(); }

bool hexHash(std::string_view hash) {
    if (hash.size() != 16) return false;
    return std::ranges::all_of(
        hash, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool hasReservedKey(const Json &value) {
    if (!value.isObject()) return false;
    const auto &obj = value.asObject();
    return obj.contains("$blob") || obj.contains("$size");
}

}  // namespace

BlobStore::BlobStore(std::string sessionDir, bool writable)
    : m_sessionDir(std::move(sessionDir)), m_writable(writable) {}

bool BlobStore::isRef(const Json &value) {
    if (!value.isObject()) return false;
    const auto &obj = value.asObject();
    if (obj.size() != 2) return false;
    const auto blob = obj.find("$blob");
    const auto size = obj.find("$size");
    return blob != obj.end() && blob->second.isString() && hexHash(blob->second.asString()) &&
           size != obj.end() && size->second.isInt() && size->second.asInt() >= 0;
}

std::string BlobStore::blobPath(std::string_view hash) const {
    return (std::filesystem::path(m_sessionDir) / "blobs" / std::string(hash)).string();
}

std::expected<Json, Error> BlobStore::writeBlob(const Json &original, std::size_t size) const {
    if (!m_writable) return std::unexpected(Error{"io_error", "blob store is read-only"});
    const std::string bytes = canonical(original);
    const std::string hash = xxh3_hex(bytes);
    const std::string path = blobPath(hash);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        auto written = writeAtomicFile(path, bytes);
        if (!written) return std::unexpected(written.error());
    }
    return objectOf({{"$blob", Json(hash)}, {"$size", Json(static_cast<std::int64_t>(size))}});
}

std::expected<Json, Error> BlobStore::readBlob(std::string_view hash) const {
    if (m_sessionDir.empty()) return std::unexpected(Error{"blob_missing", "no session blob dir"});
    auto bytes = readWholeFile(blobPath(hash));
    if (!bytes) return std::unexpected(Error{"blob_missing", "missing blob " + std::string(hash)});
    if (xxh3_hex(*bytes) != hash) {
        return std::unexpected(Error{"blob_corrupt", "blob hash mismatch " + std::string(hash)});
    }
    auto parsed = parseJson(*bytes);
    if (!parsed) return std::unexpected(Error{"blob_corrupt", "blob JSON invalid"});
    return *parsed;
}

std::expected<BlobStore::Encoded, Error> BlobStore::encodeNode(const Json &value,
                                                               bool allowContainer) const {
    if (value.isString()) {
        const std::string &text = value.asString();
        if (text.size() >= kBlobStringThreshold) {
            auto ref = writeBlob(value, text.size());
            if (!ref) return std::unexpected(ref.error());
            return Encoded{std::move(*ref), 64};
        }
        return Encoded{value, scalarSize(text)};
    }
    if (value.isInt() || value.isBool() || value.isNull()) {
        return Encoded{value, 20};
    }
    if (value.isArray()) {
        Json::Array out;
        std::size_t size = 2;
        out.reserve(value.asArray().size());
        for (const auto &item : value.asArray()) {
            auto encoded = encodeNode(item, true);
            if (!encoded) return std::unexpected(encoded.error());
            size += encoded->size + 1;
            out.push_back(std::move(encoded->value));
        }
        if (allowContainer && size >= kBlobContainerThreshold) {
            auto ref = writeBlob(value, size);
            if (!ref) return std::unexpected(ref.error());
            return Encoded{std::move(*ref), 64};
        }
        return Encoded{Json(std::move(out)), size};
    }
    if (value.isObject()) {
        if (hasReservedKey(value)) {
            if (!allowContainer) {
                // 根对象（如整个 doc/state）不能整体替换为 ref，交给调用方处理；
                // 保留原字段会导致 ref 约定冲突，这里直接写 blob 仍然安全，因为根由包装对象持有。
            }
            auto ref = writeBlob(value, 0);
            if (!ref) return std::unexpected(ref.error());
            return Encoded{std::move(*ref), 64};
        }
        Json::Object out;
        std::size_t size = 2;
        for (const auto &[key, item] : value.asObject()) {
            auto encoded = encodeNode(item, true);
            if (!encoded) return std::unexpected(encoded.error());
            size += key.size() + 3 + encoded->size;
            out.emplace(key, std::move(encoded->value));
        }
        if (allowContainer && size >= kBlobContainerThreshold) {
            auto ref = writeBlob(value, size);
            if (!ref) return std::unexpected(ref.error());
            return Encoded{std::move(*ref), 64};
        }
        return Encoded{Json(std::move(out)), size};
    }
    return Encoded{value, 4};
}

std::expected<Json, Error> BlobStore::encode(const Json &value) const {
    auto encoded = encodeNode(value, false);
    if (!encoded) return std::unexpected(encoded.error());
    return std::move(encoded->value);
}

std::expected<Json, Error> BlobStore::decode(const Json &value) const {
    if (isRef(value)) {
        const std::string &hash = value.find("$blob")->asString();
        auto loaded = readBlob(hash);
        if (!loaded) return std::unexpected(loaded.error());
        return *loaded;
    }
    if (value.isArray()) {
        Json::Array out;
        out.reserve(value.asArray().size());
        for (const auto &item : value.asArray()) {
            auto decoded = decode(item);
            if (!decoded) return std::unexpected(decoded.error());
            out.push_back(std::move(*decoded));
        }
        return Json(std::move(out));
    }
    if (value.isObject()) {
        Json::Object out;
        for (const auto &[key, item] : value.asObject()) {
            auto decoded = decode(item);
            if (!decoded) return std::unexpected(decoded.error());
            out.emplace(key, std::move(*decoded));
        }
        return Json(std::move(out));
    }
    return value;
}

std::set<std::string> BlobStore::collectRefs(const Json &wireValue) const {
    std::set<std::string> refs;
    std::vector<const Json *> stack{&wireValue};
    while (!stack.empty()) {
        const Json *current = stack.back();
        stack.pop_back();
        if (current == nullptr) continue;
        if (isRef(*current)) {
            refs.insert(current->find("$blob")->asString());
            continue;
        }
        if (current->isArray()) {
            for (const auto &item : current->asArray()) stack.push_back(&item);
        } else if (current->isObject()) {
            for (const auto &[key, item] : current->asObject()) {
                (void)key;
                stack.push_back(&item);
            }
        }
    }
    return refs;
}

std::expected<void, Error> BlobStore::garbageCollect(
    const std::set<std::string> &referenced) const {
    if (!m_writable || m_sessionDir.empty()) return {};
    const std::filesystem::path dir = std::filesystem::path(m_sessionDir) / "blobs";
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return {};
    std::vector<std::filesystem::path> remove;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) return std::unexpected(Error{"io_error", "list blobs: " + ec.message()});
        if (!entry.is_regular_file(ec) || ec) continue;
        const std::string name = entry.path().filename().string();
        if (!referenced.contains(name)) remove.push_back(entry.path());
    }
    for (const auto &path : remove) {
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
        if (rmEc) return std::unexpected(Error{"io_error", "remove blob: " + rmEc.message()});
    }
    return {};
}

}  // namespace thinking::kernel
