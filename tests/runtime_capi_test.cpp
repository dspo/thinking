#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#include "kernel/common/json.h"
#include "runtime/host/command.h"
#include "thinking/c_api.h"

using thinking::kernel::Json;
using thinking::kernel::parseJson;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string submitJson(thinking_host *host, const std::string &cmd,
                              char **errOut = nullptr) {
    char *out = nullptr;
    char *err = nullptr;
    const int rc = thinking_host_submit(host, cmd.c_str(), &out, &err);
    check(rc == 0, "capi.submit.rc0");
    if (err != nullptr) thinking_free(err);
    if (errOut != nullptr) *errOut = out;
    std::string text = out != nullptr ? out : "";
    if (errOut == nullptr && out != nullptr) thinking_free(out);
    return text;
}

int main() {
    const auto root = std::filesystem::temp_directory_path() / "thinking-capi-test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    check(std::string(thinking_version()) == "0.1.0", "capi.version");

    thinking_host *host = nullptr;
    char *err = nullptr;
    const std::string options = "{\"sessionsRoot\":\"" + root.string() + "\"}";
    int rc = thinking_host_new(options.c_str(), &host, &err);
    check(rc == 0 && host != nullptr && err == nullptr, "capi.host_new");
    if (err != nullptr) thinking_free(err);

    auto list = parseJson(submitJson(host, R"({"id":1,"cmd":"listSessions"})"));
    check(list && list->find("id")->asInt() == 1 && list->find("ok")->asBool() &&
              list->find("result")->find("sessions")->isArray(),
          "capi.submit.list_sessions_shape");

    auto created = parseJson(
        submitJson(host, R"({"id":2,"cmd":"createSession","cwd":"/tmp","title":"Capi Session"})"));
    check(created && created->find("ok")->asBool(), "capi.submit.create_session");
    const std::string sessionId =
        created ? created->find("result")->find("sessionId")->asString() : "";

    auto wake = parseJson(
        submitJson(host, R"({"id":3,"cmd":"wakeState","session":")" + sessionId + R"("})"));
    check(wake && wake->find("ok")->asBool() && !wake->find("result")->find("active")->asBool(),
          "capi.submit.wake_state");

    char *pollOut = nullptr;
    char *pollErr = nullptr;
    rc = thinking_host_poll(host, 4, 10, &pollOut, &pollErr);
    check(rc == 0 && pollErr == nullptr && pollOut != nullptr && std::string(pollOut) == "[]",
          "capi.poll_empty_array");
    if (pollOut != nullptr) thinking_free(pollOut);

    char *queryOut = nullptr;
    char *queryErr = nullptr;
    const std::string query = "{\"session\":\"" + sessionId + "\"}";
    rc = thinking_host_query(host, query.c_str(), &queryOut, &queryErr);
    check(rc == 0 && queryErr == nullptr, "capi.query.wake_state_rc");
    Json queryJson;
    bool queryParsed = false;
    if (queryOut != nullptr) {
        auto parsedQuery = parseJson(queryOut);
        if (parsedQuery) {
            queryJson = *parsedQuery;
            queryParsed = true;
        }
    }
    check(queryParsed && !queryJson.find("active")->asBool() && queryJson.find("at")->isNull(),
          "capi.query.wake_state_shape");
    if (queryOut != nullptr) thinking_free(queryOut);

    auto view = parseJson(
        submitJson(host, R"({"id":4,"cmd":"openView","session":")" + sessionId + R"("})"));
    check(view && view->find("ok")->asBool() && view->find("result")->find("viewId")->isString() &&
              view->find("result")->find("entries")->isArray(),
          "capi.submit.open_view_shape");

    auto badView = parseJson(submitJson(host, R"({"id":5,"cmd":"openView"})"));
    check(badView && !badView->find("ok")->asBool() &&
              badView->find("error")->find("code")->asString() == "invalid_args",
          "capi.submit.error_response_shape");
    auto unknown = parseJson(submitJson(host, R"({"id":6,"cmd":"whatever"})"));
    check(unknown && !unknown->find("ok")->asBool() &&
              unknown->find("error")->find("code")->asString() == "unknown_command",
          "capi.submit.unknown_command_response");

    char *badOut = nullptr;
    char *badErr = nullptr;
    rc = thinking_host_submit(host, "{not json", &badOut, &badErr);
    check(rc != 0 && badErr != nullptr && badOut == nullptr, "capi.submit.invalid_json_rc");
    if (badErr != nullptr) thinking_free(badErr);

    thinking_host *badHost = nullptr;
    err = nullptr;
    rc = thinking_host_new("{}", &badHost, &err);
    check(rc != 0 && badHost == nullptr && err != nullptr, "capi.host_new.missing_root");
    if (err != nullptr) thinking_free(err);

    auto shutdown = parseJson(submitJson(host, R"({"id":7,"cmd":"shutdown"})"));
    check(shutdown && shutdown->find("ok")->asBool(), "capi.submit.shutdown");
    thinking_host_free(host);
    thinking_host_free(nullptr);
    std::filesystem::remove_all(root);
    return g_fail == 0 ? 0 : 1;
}
