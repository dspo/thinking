#include "thinking/c_api.h"

#include <memory>
#include <string>
#include <utility>

#include "kernel/common/json.h"
#include "runtime/boundary/ffi.h"
#include "runtime/host/command.h"
#include "thinking/host.h"
#include "thinking/version.h"

struct thinking_host {
    std::unique_ptr<thinking::Host> host;
};

namespace {

char *dupString(const std::string &text) { return thinking::boundary::ffi::dupCString(text); }

char *errorJson(const thinking::kernel::Error &error) {
    return dupString(thinking::kernel::canonical(
        thinking::kernel::objectOf({{"code", thinking::kernel::Json(error.code)},
                                    {"message", thinking::kernel::Json(error.message)}})));
}

void setOut(char **target, const std::string &text) {
    if (target != nullptr) *target = dupString(text);
}

void setErr(char **err, const thinking::kernel::Error &error) {
    if (err != nullptr) *err = errorJson(error);
}

void clearOut(char **target) {
    if (target != nullptr) *target = nullptr;
}

}  // namespace

extern "C" {

const char *thinking_version(void) { return THINKING_VERSION; }

void thinking_free(char *s) { thinking::boundary::ffi::freeCString(s); }

int thinking_host_new(const char *options_json, thinking_host **out, char **err_json) {
    if (out == nullptr) return 1;
    *out = nullptr;
    clearOut(err_json);
    if (options_json == nullptr) {
        setErr(err_json, thinking::kernel::Error{"invalid_options", "options_json required"});
        return 1;
    }
    auto parsed = thinking::kernel::parseJson(options_json);
    if (!parsed || !parsed->isObject()) {
        setErr(err_json, thinking::kernel::Error{"invalid_options", "invalid options JSON"});
        return 1;
    }
    thinking::HostOptions options;
    const auto &obj = *parsed;
    if (const auto *root = obj.find("sessionsRoot"); root && root->isString()) {
        options.sessionsRoot = root->asString();
    }
    if (const auto *dir = obj.find("extensionsDir"); dir && dir->isString()) {
        options.extensionsDir = dir->asString();
    }
    if (const auto *bundle = obj.find("builtinsBundlePath"); bundle && bundle->isString()) {
        options.builtinsBundlePath = bundle->asString();
    }
    if (const auto *maxParallel = obj.find("maxParallel"); maxParallel && maxParallel->isInt()) {
        options.maxParallel = static_cast<int>(maxParallel->asInt());
    }
    if (const auto *threads = obj.find("runtimeThreads"); threads && threads->isInt()) {
        options.runtimeThreads = static_cast<int>(threads->asInt());
    }
    auto host = thinking::Host::create(std::move(options));
    if (!host) {
        setErr(err_json, host.error());
        return 1;
    }
    auto wrapper = std::make_unique<thinking_host>();
    wrapper->host = std::move(*host);
    *out = wrapper.release();
    return 0;
}

void thinking_host_free(thinking_host *host) {
    if (host == nullptr) return;
    std::unique_ptr<thinking_host> owner(host);
}

int thinking_host_submit(thinking_host *host, const char *command_json, char **out_json,
                         char **err_json) {
    clearOut(out_json);
    clearOut(err_json);
    if (host == nullptr || !host->host) {
        setErr(err_json, thinking::kernel::Error{"invalid_host", "host is null"});
        return 1;
    }
    if (command_json == nullptr) {
        setErr(err_json, thinking::kernel::Error{"invalid_command", "command_json required"});
        return 1;
    }
    auto parsed = thinking::kernel::parseJson(command_json);
    if (!parsed) {
        setErr(err_json, thinking::kernel::Error{"invalid_command", "invalid command JSON"});
        return 1;
    }
    auto envelope = thinking::runtime::parseCommandEnvelope(*parsed);
    if (!envelope) {
        setErr(err_json, envelope.error());
        return 1;
    }
    auto result = host->host->submit(*envelope);
    if (result) {
        const auto response = thinking::runtime::makeResponse(envelope->id, *result);
        setOut(out_json, thinking::kernel::canonical(response));
        return 0;
    }
    const auto response = thinking::runtime::makeErrorResponse(envelope->id, result.error());
    setOut(out_json, thinking::kernel::canonical(response));
    return 0;
}

int thinking_host_poll(thinking_host *host, int max_events, int timeout_ms, char **out_json,
                       char **err_json) {
    clearOut(out_json);
    clearOut(err_json);
    if (host == nullptr || !host->host) {
        setErr(err_json, thinking::kernel::Error{"invalid_host", "host is null"});
        return 1;
    }
    auto events = host->host->poll(max_events, timeout_ms);
    if (!events) {
        setErr(err_json, events.error());
        return 1;
    }
    thinking::kernel::Json::Array array;
    for (const auto &event : *events) array.push_back(event);
    setOut(out_json, thinking::kernel::canonical(thinking::kernel::Json(std::move(array))));
    return 0;
}

int thinking_host_query(thinking_host *host, const char *query_json, char **out_json,
                        char **err_json) {
    clearOut(out_json);
    clearOut(err_json);
    if (host == nullptr || !host->host) {
        setErr(err_json, thinking::kernel::Error{"invalid_host", "host is null"});
        return 1;
    }
    if (query_json == nullptr) {
        setErr(err_json, thinking::kernel::Error{"invalid_query", "query_json required"});
        return 1;
    }
    auto parsed = thinking::kernel::parseJson(query_json);
    if (!parsed || !parsed->isObject()) {
        setErr(err_json, thinking::kernel::Error{"invalid_query", "invalid query JSON"});
        return 1;
    }
    const auto *session = parsed->find("session");
    if (!session) session = parsed->find("sessionId");
    if (!session || !session->isString()) {
        setErr(err_json, thinking::kernel::Error{"invalid_query", "session required"});
        return 1;
    }
    auto result = host->host->wakeState(session->asString());
    if (!result) {
        setErr(err_json, result.error());
        return 1;
    }
    setOut(out_json, thinking::kernel::canonical(*result));
    return 0;
}

}  // extern "C"
