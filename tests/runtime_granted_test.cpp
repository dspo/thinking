#include <sqlite3.h>
#include <sys/stat.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "runtime/boundary/ffi.h"
#include "runtime/effect/granted_provider.h"

using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::runtime::EffectContext;
using thinking::runtime::GrantedProvider;
using thinking::runtime::GrantedReadCache;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static bool execSql(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

static std::string queryText(sqlite3 *db, const std::string &sql) {
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return "<err>";
    std::string out = "<none>";
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(stmt, 0);
        if (t != nullptr) out = thinking::boundary::ffi::charsOf(t);
    }
    sqlite3_finalize(stmt);
    return out;
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-granted-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string grantedFile = baseStr + "/granted/file.txt";
    const std::string otherFile = baseStr + "/other.txt";
    const std::string dbPath = baseStr + "/opencode.db";

    sqlite3 *db = nullptr;
    check(sqlite3_open(dbPath.c_str(), &db) == SQLITE_OK, "granted.setup.db");
    const char *schema =
        "CREATE TABLE credential (id text PRIMARY KEY, integration_id text, label text NOT NULL,"
        " value text NOT NULL, connector_id text, method_id text, active integer,"
        " time_created integer NOT NULL, time_updated integer NOT NULL)";
    check(execSql(db, schema), "granted.setup.schema");
    check(execSql(db,
                  "INSERT INTO credential VALUES "
                  "('cred_1','existing','keep-label','old-value',NULL,NULL,1,100,100)"),
          "granted.setup.row_existing");
    check(execSql(db,
                  "INSERT INTO credential VALUES "
                  "('cred_2','other','other-label','other-value',NULL,NULL,1,100,100)"),
          "granted.setup.row_other");
    sqlite3_close(db);

    GrantedProvider provider({grantedFile}, {{"opencode", dbPath}});
    EffectContext ctx;
    ctx.cwd = baseStr;

    auto write = provider.perform(
        "granted.write", objectOf({{"path", Json(grantedFile)}, {"content", Json("hello")}}), ctx);
    check(write.has_value(), "granted.write.ok");
    auto read = provider.perform("granted.read", objectOf({{"path", Json(grantedFile)}}), ctx);
    check(read.has_value() && read->find("content")->asString() == "hello", "granted.read.ok");
    struct stat st{};
    check(::stat(grantedFile.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
          "granted.write.mode_0600");
    // granted.read 宿主机缓存：同一 Host/GrantedReadCache 内按 size+mtime 复用；
    // 文件变化(mtime/size)或 granted.write 后失效，绝不返回陈旧内容。
    {
        const std::string cacheFile = baseStr + "/granted/cache.txt";
        auto cache = std::make_shared<GrantedReadCache>();
        GrantedProvider cached({cacheFile}, {}, cache);
        check(cached
                  .perform("granted.write",
                           objectOf({{"path", Json(cacheFile)}, {"content", Json("alpha")}}), ctx)
                  .has_value(),
              "granted.cache.write_v1");
        auto first = cached.perform("granted.read", objectOf({{"path", Json(cacheFile)}}), ctx);
        check(first.has_value() && first->find("content")->asString() == "alpha",
              "granted.cache.read_v1");
#if !defined(_WIN32)
        ::chmod(cacheFile.c_str(), 0);
#endif
        auto cachedHit = cached.perform("granted.read", objectOf({{"path", Json(cacheFile)}}), ctx);
        check(cachedHit.has_value() && cachedHit->find("content")->asString() == "alpha",
              "granted.cache.reused_without_reread");
#if !defined(_WIN32)
        ::chmod(cacheFile.c_str(), 0600);
#endif
        auto wroteV2 =
            cached.perform("granted.write",
                           objectOf({{"path", Json(cacheFile)}, {"content", Json("bravo")}}), ctx);
        check(wroteV2.has_value(), "granted.cache.write_v2");
        auto afterWrite =
            cached.perform("granted.read", objectOf({{"path", Json(cacheFile)}}), ctx);
        check(afterWrite.has_value() && afterWrite->find("content")->asString() == "bravo",
              "granted.cache.invalidated_on_write");
        auto external = thinking::kernel::writeAtomicFile(cacheFile, "charlie");
        check(external.has_value(), "granted.cache.external_write");
        auto afterExternal =
            cached.perform("granted.read", objectOf({{"path", Json(cacheFile)}}), ctx);
        check(afterExternal.has_value() && afterExternal->find("content")->asString() == "charlie",
              "granted.cache.refreshed_on_change");
    }

    auto deniedRead = provider.perform("granted.read", objectOf({{"path", Json(otherFile)}}), ctx);
    check(!deniedRead.has_value() && deniedRead.error().code == "granted_denied",
          "granted.read.denied");
    auto deniedWrite = provider.perform(
        "granted.write", objectOf({{"path", Json(otherFile)}, {"content", Json("x")}}), ctx);
    check(!deniedWrite.has_value() && deniedWrite.error().code == "granted_denied" &&
              !std::filesystem::exists(otherFile),
          "granted.write.denied_no_file");

    auto oldValue =
        provider.perform("granted.readStore",
                         objectOf({{"name", Json("opencode")}, {"key", Json("existing")}}), ctx);
    check(oldValue.has_value() && oldValue->find("value")->asString() == "old-value",
          "granted.store.read_existing");
    auto missingValue = provider.perform(
        "granted.readStore", objectOf({{"name", Json("opencode")}, {"key", Json("missing")}}), ctx);
    check(missingValue.has_value() && missingValue->find("value")->asString().empty(),
          "granted.store.read_missing_empty");
    auto update = provider.perform(
        "granted.writeStore",
        objectOf(
            {{"name", Json("opencode")}, {"key", Json("existing")}, {"value", Json("new-value")}}),
        ctx);
    check(update.has_value(), "granted.store.update_ok");
    sqlite3 *checkDb = nullptr;
    check(sqlite3_open(dbPath.c_str(), &checkDb) == SQLITE_OK, "granted.reopen.db");
    check(queryText(checkDb, "SELECT value FROM credential WHERE id='cred_1'") == "new-value",
          "granted.store.updated_value");
    check(queryText(checkDb, "SELECT label FROM credential WHERE id='cred_1'") == "keep-label",
          "granted.store.preserved_label");
    check(queryText(checkDb, "SELECT value FROM credential WHERE id='cred_2'") == "other-value",
          "granted.store.unrelated_untouched");
    sqlite3_close(checkDb);

    auto insert = provider.perform(
        "granted.writeStore",
        objectOf(
            {{"name", Json("opencode")}, {"key", Json("fresh")}, {"value", Json("fresh-value")}}),
        ctx);
    check(insert.has_value(), "granted.store.insert_ok");
    auto freshRead = provider.perform(
        "granted.readStore", objectOf({{"name", Json("opencode")}, {"key", Json("fresh")}}), ctx);
    check(freshRead.has_value() && freshRead->find("value")->asString() == "fresh-value",
          "granted.store.insert_read");
    check(sqlite3_open(dbPath.c_str(), &checkDb) == SQLITE_OK, "granted.reopen.db2");
    check(queryText(checkDb, "SELECT active FROM credential WHERE integration_id='fresh'") == "1",
          "granted.store.insert_active");
    check(queryText(checkDb, "SELECT COUNT(*) FROM credential WHERE integration_id='existing'") ==
              "1",
          "granted.store.update_no_duplicate");
    sqlite3_close(checkDb);

    auto deniedStore = provider.perform(
        "granted.readStore", objectOf({{"name", Json("nope")}, {"key", Json("k")}}), ctx);
    check(!deniedStore.has_value() && deniedStore.error().code == "granted_denied",
          "granted.store.ungranted_read_fail_closed");
    auto deniedStoreWrite = provider.perform(
        "granted.writeStore",
        objectOf({{"name", Json("nope")}, {"key", Json("k")}, {"value", Json("v")}}), ctx);
    check(!deniedStoreWrite.has_value() && deniedStoreWrite.error().code == "granted_denied",
          "granted.store.ungranted_write_fail_closed");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
