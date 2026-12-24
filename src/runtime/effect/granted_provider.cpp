#include "runtime/effect/granted_provider.h"

#include <sqlite3.h>
#include <sys/stat.h>

#include <algorithm>
#include <filesystem>
#include <random>
#include <string>
#include <utility>

#include "kernel/commit/builder.h"
#include "kernel/common/io.h"
#include "runtime/boundary/ffi.h"
#include "runtime/effect/fence.h"

namespace thinking::runtime {

namespace {

std::string makeCredentialId(const std::string &key) {
    std::random_device rd;
    const std::uint64_t value = (static_cast<std::uint64_t>(rd()) << 32U) | rd();
    return "cred_" + key + "_" + std::to_string(value);
}

struct DbHandle {
    sqlite3 *db = nullptr;
    ~DbHandle() {
        if (db != nullptr) sqlite3_close(db);
    }
};

bool execSql(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

constexpr const char *kSchemaSql =
    "CREATE TABLE IF NOT EXISTS credential ("
    "id text PRIMARY KEY, integration_id text, label text NOT NULL, value text NOT NULL,"
    "connector_id text, method_id text, active integer,"
    "time_created integer NOT NULL, time_updated integer NOT NULL)";

std::expected<std::string, kernel::Error> readStoreValue(const std::string &name,
                                                         const std::string &key,
                                                         const std::string &path,
                                                         bool requireExisting) {
    std::error_code ec;
    if (requireExisting && !std::filesystem::exists(path, ec)) {
        return std::unexpected(kernel::Error{"store_error", "granted store not found: " + name});
    }
    DbHandle handle;
    if (sqlite3_open_v2(path.c_str(), &handle.db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (requireExisting) {
            return std::unexpected(
                kernel::Error{"store_error", "cannot open granted store: " + name});
        }
        return std::string();
    }
    sqlite3_stmt *stmt = nullptr;
    const char *sql =
        "SELECT value FROM credential WHERE integration_id = ? "
        "ORDER BY active DESC, time_created DESC, id DESC LIMIT 1";
    if (sqlite3_prepare_v2(handle.db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return std::string();
    }
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    std::string value;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(stmt, 0);
        if (text != nullptr) value.assign(thinking::boundary::ffi::charsOf(text));
    }
    sqlite3_finalize(stmt);
    return value;
}

std::expected<void, kernel::Error> writeStoreValue(const std::string &name, const std::string &key,
                                                   const std::string &value,
                                                   const std::string &path) {
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    DbHandle handle;
    if (sqlite3_open_v2(path.c_str(), &handle.db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        nullptr) != SQLITE_OK) {
        return std::unexpected(kernel::Error{"store_error", "cannot open granted store: " + name});
    }
    if (!execSql(handle.db, kSchemaSql)) {
        return std::unexpected(kernel::Error{"store_error", "cannot ensure credential schema"});
    }
    const std::int64_t now = kernel::systemNowMs();
    sqlite3_stmt *findStmt = nullptr;
    const char *findSql =
        "SELECT id FROM credential WHERE integration_id = ? "
        "ORDER BY active DESC, time_created DESC, id DESC LIMIT 1";
    if (sqlite3_prepare_v2(handle.db, findSql, -1, &findStmt, nullptr) != SQLITE_OK) {
        return std::unexpected(kernel::Error{"store_error", "credential select failed"});
    }
    sqlite3_bind_text(findStmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    std::string existingId;
    if (sqlite3_step(findStmt) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(findStmt, 0);
        if (text != nullptr) existingId.assign(thinking::boundary::ffi::charsOf(text));
    }
    sqlite3_finalize(findStmt);
    if (!existingId.empty()) {
        sqlite3_stmt *updateStmt = nullptr;
        const char *sql = "UPDATE credential SET value = ?, time_updated = ? WHERE id = ?";
        if (sqlite3_prepare_v2(handle.db, sql, -1, &updateStmt, nullptr) != SQLITE_OK) {
            return std::unexpected(kernel::Error{"store_error", "credential update prepare"});
        }
        sqlite3_bind_text(updateStmt, 1, value.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(updateStmt, 2, now);
        sqlite3_bind_text(updateStmt, 3, existingId.c_str(), -1, SQLITE_TRANSIENT);
        const int rc = sqlite3_step(updateStmt);
        sqlite3_finalize(updateStmt);
        if (rc != SQLITE_DONE) {
            return std::unexpected(kernel::Error{"store_error", "credential update failed"});
        }
        return {};
    }
    if (!execSql(handle.db, "BEGIN IMMEDIATE")) {
        return std::unexpected(kernel::Error{"store_error", "credential transaction failed"});
    }
    sqlite3_stmt *deactivate = nullptr;
    const char *deactivateSql = "UPDATE credential SET active = 0 WHERE integration_id = ?";
    if (sqlite3_prepare_v2(handle.db, deactivateSql, -1, &deactivate, nullptr) != SQLITE_OK) {
        execSql(handle.db, "ROLLBACK");
        return std::unexpected(kernel::Error{"store_error", "credential deactivate prepare"});
    }
    sqlite3_bind_text(deactivate, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(deactivate);
    sqlite3_finalize(deactivate);
    sqlite3_stmt *insert = nullptr;
    const char *insertSql =
        "INSERT INTO credential (id, integration_id, label, value, active, time_created, "
        "time_updated) VALUES (?, ?, ?, ?, 1, ?, ?)";
    if (sqlite3_prepare_v2(handle.db, insertSql, -1, &insert, nullptr) != SQLITE_OK) {
        execSql(handle.db, "ROLLBACK");
        return std::unexpected(kernel::Error{"store_error", "credential insert prepare"});
    }
    const std::string newId = makeCredentialId(key);
    sqlite3_bind_text(insert, 1, newId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(insert, 2, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(insert, 3, "thinking", -1, SQLITE_STATIC);
    sqlite3_bind_text(insert, 4, value.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(insert, 5, now);
    sqlite3_bind_int64(insert, 6, now);
    const int rc = sqlite3_step(insert);
    sqlite3_finalize(insert);
    if (rc != SQLITE_DONE || !execSql(handle.db, "COMMIT")) {
        execSql(handle.db, "ROLLBACK");
        return std::unexpected(kernel::Error{"store_error", "credential insert failed"});
    }
    return {};
}

}  // namespace

std::expected<std::string, kernel::Error> GrantedReadCache::read(const std::string &path) const {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return std::unexpected(kernel::Error{"io_error", "stat granted file failed"});
    const auto writeTime = std::filesystem::last_write_time(path, ec);
    if (ec) return std::unexpected(kernel::Error{"io_error", "stat granted file failed"});
    const auto mtime = writeTime.time_since_epoch().count();
    {
        std::scoped_lock lock(m_mutex);
        const auto found = m_entries.find(path);
        if (found != m_entries.end() && found->second.size == static_cast<std::uint64_t>(size) &&
            found->second.mtime == static_cast<std::int64_t>(mtime)) {
            return found->second.content;
        }
    }
    auto content = kernel::readWholeFile(path);
    if (!content) return std::unexpected(content.error());
    {
        std::scoped_lock lock(m_mutex);
        m_entries[path] =
            Entry{static_cast<std::uint64_t>(size), static_cast<std::int64_t>(mtime), *content};
    }
    return *content;
}

void GrantedReadCache::invalidate(const std::string &path) {
    std::scoped_lock lock(m_mutex);
    m_entries.erase(path);
}

GrantedProvider::GrantedProvider(std::vector<std::string> grantedFiles,
                                 std::map<std::string, std::string> grantedStores,
                                 std::shared_ptr<GrantedReadCache> readCache)
    : m_grantedFiles(std::move(grantedFiles)),
      m_grantedStores(std::move(grantedStores)),
      m_readCache(std::move(readCache)) {
    for (auto &file : m_grantedFiles) file = canonicalForFence(file);
}

bool GrantedProvider::isGrantedFile(std::string_view path) const {
    const std::string canonical = canonicalForFence(path);
    return std::ranges::any_of(
        m_grantedFiles, [&canonical](const std::string &allowed) { return canonical == allowed; });
}

std::expected<kernel::Json, kernel::Error> GrantedProvider::perform(
    const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const {
    (void)ctx;
    if (kind == "granted.read" || kind == "granted.write") {
        const kernel::Json *pathArg = args.find("path");
        if (!pathArg || !pathArg->isString()) {
            return std::unexpected(kernel::Error{"granted_denied", "path required"});
        }
        auto resolved = resolvePath(pathArg->asString(), ctx.cwd);
        if (!resolved) return std::unexpected(resolved.error());
        if (!isGrantedFile(*resolved)) {
            return std::unexpected(kernel::Error{"granted_denied", "file path not granted"});
        }
        if (kind == "granted.read") {
            std::expected<std::string, kernel::Error> content =
                m_readCache != nullptr ? m_readCache->read(*resolved)
                                       : kernel::readWholeFile(*resolved);
            if (!content) return std::unexpected(content.error());
            return kernel::objectOf({{"content", kernel::Json(*content)}});
        }
        const kernel::Json *content = args.find("content");
        if (!content || !content->isString()) {
            return std::unexpected(kernel::Error{"granted_denied", "content required"});
        }
        auto written = kernel::writeAtomicFile(*resolved, content->asString());
        if (!written) return std::unexpected(written.error());
        if (m_readCache != nullptr) m_readCache->invalidate(*resolved);
        return kernel::Json::object();
    }
    if (kind == "granted.readStore" || kind == "granted.writeStore") {
        const kernel::Json *nameArg = args.find("name");
        const kernel::Json *keyArg = args.find("key");
        if (!nameArg || !nameArg->isString() || !keyArg || !keyArg->isString()) {
            return std::unexpected(kernel::Error{"granted_denied", "name/key required"});
        }
        const auto storeIt = m_grantedStores.find(nameArg->asString());
        if (storeIt == m_grantedStores.end()) {
            return std::unexpected(
                kernel::Error{"granted_denied", "store not granted: " + nameArg->asString()});
        }
        if (kind == "granted.readStore") {
            auto value =
                readStoreValue(nameArg->asString(), keyArg->asString(), storeIt->second, false);
            if (!value) return std::unexpected(value.error());
            return kernel::objectOf({{"value", kernel::Json(*value)}});
        }
        const kernel::Json *value = args.find("value");
        if (!value || !value->isString()) {
            return std::unexpected(kernel::Error{"granted_denied", "value required"});
        }
        auto written = writeStoreValue(nameArg->asString(), keyArg->asString(), value->asString(),
                                       storeIt->second);
        if (!written) return std::unexpected(written.error());
        return kernel::Json::object();
    }
    return std::unexpected(kernel::Error{"unsupported_effect", "unknown granted kind " + kind});
}

}  // namespace thinking::runtime
