#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/state/fold.h"
#include "runtime/host/command.h"
#include "thinking/host.h"
#include "thinking/version.h"

namespace {

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::canonical;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::parseJson;
using thinking::kernel::SessionStore;

struct GlobalOptions {
    HostOptions host;
    bool virtualTime = false;
};

std::string defaultSessionsRoot() {
    if (const char *env = std::getenv("THINKING_SESSIONS_ROOT"); env != nullptr && *env != '\0') {
        return env;
    }
    const char *home = std::getenv("HOME");
    return std::string(home == nullptr ? "." : home) + "/.local/share/thinking/sessions";
}

std::optional<std::string> takeFlagValue(std::vector<std::string> &args, std::size_t &index,
                                         std::string_view flag) {
    if (args[index] == flag && index + 1 < args.size()) {
        std::string value = args[index + 1];
        args.erase(args.begin() + static_cast<std::ptrdiff_t>(index),
                   args.begin() + static_cast<std::ptrdiff_t>(index + 2));
        return value;
    }
    return std::nullopt;
}

GlobalOptions parseGlobalOptions(std::vector<std::string> &args) {
    GlobalOptions options;
    options.host.sessionsRoot = defaultSessionsRoot();
    for (std::size_t i = 0; i < args.size();) {
        if (auto value = takeFlagValue(args, i, "--sessions-root")) {
            options.host.sessionsRoot = *value;
            continue;
        }
        if (auto value = takeFlagValue(args, i, "--extensions-dir")) {
            options.host.extensionsDir = *value;
            continue;
        }
        if (auto value = takeFlagValue(args, i, "--granted-store")) {
            const std::size_t eq = value->find('=');
            if (eq != std::string::npos) {
                options.host.grantedStores.insert_or_assign(value->substr(0, eq),
                                                            value->substr(eq + 1));
            }
            continue;
        }
        if (args[i] == "--virtual-time") {
            options.virtualTime = true;
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
    if (options.virtualTime) {
        auto counter = std::make_shared<std::int64_t>(1700000000000LL);
        options.host.clock = [counter] {
            (*counter) += 1;
            return *counter;
        };
    }
    return options;
}

std::expected<Json, Error> submitCommand(Host &host, std::string_view cmd, Json args) {
    CommandEnvelope envelope;
    envelope.id = 1;
    envelope.cmd = std::string(cmd);
    envelope.args = std::move(args);
    return host.submit(envelope);
}

int fail(const Error &error) {
    std::cerr << error.code << ": " << error.message << "\n";
    return 1;
}

int commandNew(Host &host, std::vector<std::string> args) {
    Json::Object payload;
    for (std::size_t i = 0; i < args.size();) {
        if (auto value = takeFlagValue(args, i, "--cwd")) {
            payload.emplace("cwd", Json(*value));
            continue;
        }
        if (auto value = takeFlagValue(args, i, "--model")) {
            payload.emplace("model", Json(*value));
            continue;
        }
        if (auto value = takeFlagValue(args, i, "--provider")) {
            payload.emplace("provider", Json(*value));
            continue;
        }
        if (auto value = takeFlagValue(args, i, "--title")) {
            payload.emplace("title", Json(*value));
            continue;
        }
        return fail(Error{"invalid_args", "unknown new option " + args[i]});
    }
    auto result = submitCommand(host, "createSession", Json(std::move(payload)));
    if (!result) return fail(result.error());
    std::cout << result->find("sessionId")->asString() << "\n";
    return 0;
}

int commandList(Host &host, const std::vector<std::string> &args) {
    bool includeArchived = false;
    for (const auto &arg : args) {
        if (arg == "--all") {
            includeArchived = true;
        } else {
            return fail(Error{"invalid_args", "unknown list option " + arg});
        }
    }
    Json payload = Json::object();
    if (includeArchived) payload.asObject().emplace("includeArchived", Json(true));
    auto result = submitCommand(host, "listSessions", std::move(payload));
    if (!result) return fail(result.error());
    for (const auto &item : result->find("sessions")->asArray()) {
        std::cout << item.find("sessionId")->asString() << "\t" << item.find("title")->asString()
                  << "\t" << item.find("cwd")->asString() << "\t" << item.find("model")->asString()
                  << "\t" << item.find("updatedAt")->asInt() << "\n";
    }
    return 0;
}

int commandFork(Host &host, std::vector<std::string> args) {
    if (args.empty()) return fail(Error{"invalid_args", "sessionId required"});
    const std::string sessionId = args[0];
    Json::Object payload{{"session", Json(sessionId)}};
    for (std::size_t i = 1; i < args.size();) {
        if (auto value = takeFlagValue(args, i, "--at-entry")) {
            payload.emplace("atEntryId", Json(*value));
            continue;
        }
        return fail(Error{"invalid_args", "unknown fork option " + args[i]});
    }
    auto result = submitCommand(host, "fork", Json(std::move(payload)));
    if (!result) return fail(result.error());
    std::cout << result->find("sessionId")->asString() << "\n";
    return 0;
}

int commandRename(Host &host, std::vector<std::string> args) {
    if (args.size() < 2) return fail(Error{"invalid_args", "sessionId and title required"});
    const std::string &sessionId = args[0];
    std::string title;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (!title.empty()) title.push_back(' ');
        title += args[i];
    }
    auto result = submitCommand(host, "rename",
                                objectOf({{"session", Json(sessionId)}, {"title", Json(title)}}));
    if (!result) return fail(result.error());
    std::cout << canonical(*result) << "\n";
    return 0;
}

int commandArchive(Host &host, std::vector<std::string> args) {
    if (args.size() != 1) return fail(Error{"invalid_args", "sessionId required"});
    auto result = submitCommand(host, "archive", objectOf({{"session", Json(args[0])}}));
    if (!result) return fail(result.error());
    std::cout << canonical(*result) << "\n";
    return 0;
}

int commandShow(const HostOptions &options, std::vector<std::string> args) {
    if (args.empty()) return fail(Error{"invalid_args", "sessionId required"});
    const std::string sessionId = args[0];
    const bool jsonOutput = std::ranges::find(args, std::string("--json")) != args.end();
    SessionStore store(options.sessionsRoot);
    auto session = store.openReadOnly(sessionId);
    if (!session) return fail(session.error());
    const auto &state = session->state();
    if (jsonOutput) {
        std::cout << canonical(objectOf(
                         {{"sessionId", Json(sessionId)},
                          {"seq", Json(static_cast<std::int64_t>(state.seq))},
                          {"entries", Json(static_cast<std::int64_t>(state.entries.size()))},
                          {"docs", Json(static_cast<std::int64_t>(state.docs.size()))},
                          {"tasks", Json(static_cast<std::int64_t>(state.tasks.size()))},
                          {"head", state.head ? Json(*state.head) : Json(nullptr)},
                          {"stateHash", Json(thinking::kernel::stateHash(state))}}))
                  << "\n";
    } else {
        std::cout << "sessionId=" << sessionId << " seq=" << state.seq
                  << " entries=" << state.entries.size() << " docs=" << state.docs.size()
                  << " tasks=" << state.tasks.size() << "\n";
    }
    return 0;
}

int commandFold(const HostOptions &options, const std::vector<std::string> &args) {
    if (args.empty()) return fail(Error{"invalid_args", "sessionId required"});
    SessionStore store(options.sessionsRoot);
    auto session = store.openReadOnly(args[0]);
    if (!session) return fail(session.error());
    std::cout << canonical(thinking::kernel::stateToJson(session->state())) << "\n";
    return 0;
}

int commandView(Host &host, std::vector<std::string> args) {
    if (args.empty()) return fail(Error{"invalid_args", "sessionId required"});
    const std::string sessionId = args[0];
    Json::Object payload{{"session", Json(sessionId)}};
    bool jsonOutput = false;
    for (std::size_t i = 1; i < args.size();) {
        if (auto value = takeFlagValue(args, i, "--cursor")) {
            payload.emplace("cursor", Json(static_cast<std::int64_t>(std::stoll(*value))));
            continue;
        }
        if (auto value = takeFlagValue(args, i, "--max")) {
            payload.emplace(
                "window", objectOf({{"max", Json(static_cast<std::int64_t>(std::stoll(*value)))}}));
            continue;
        }
        if (args[i] == "--json") {
            jsonOutput = true;
            args.erase(args.begin() + 1);
            continue;
        }
        return fail(Error{"invalid_args", "unknown view option " + args[i]});
    }
    auto result = submitCommand(host, "openView", Json(std::move(payload)));
    if (!result) return fail(result.error());
    if (jsonOutput) {
        std::cout << canonical(*result) << "\n";
    } else {
        std::cout << "viewId=" << result->find("viewId")->asString()
                  << " cursor=" << result->find("cursor")->asInt()
                  << " entries=" << result->find("entries")->asArray().size() << "\n";
    }
    return 0;
}

int commandPrompt(Host &host, std::vector<std::string> args) {
    if (args.size() < 2) return fail(Error{"invalid_args", "sessionId and text required"});
    const std::string sessionId = args[0];
    const std::string text = args[1];
    std::string mode = "prompt";
    for (std::size_t i = 2; i < args.size();) {
        if (auto value = takeFlagValue(args, i, "--mode")) {
            mode = *value;
            continue;
        }
        return fail(Error{"invalid_args", "unknown prompt option " + args[i]});
    }
    auto result = submitCommand(
        host, "sendInput",
        objectOf({{"session", Json(sessionId)}, {"text", Json(text)}, {"mode", Json(mode)}}));
    if (!result) return fail(result.error());
    std::cout << canonical(*result) << "\n";
    return 0;
}

int commandWatch(Host &host, const std::vector<std::string> &args) {
    if (args.empty()) return fail(Error{"invalid_args", "sessionId required"});
    while (true) {
        auto events = host.poll(32, 200);
        if (!events) return fail(events.error());
        for (const auto &event : *events) {
            std::cout << canonical(event) << "\n";
        }
        std::cout.flush();
    }
}

int commandExport(Host &host, std::vector<std::string> args) {
    if (args.empty()) return fail(Error{"invalid_args", "sessionId required"});
    const std::string sessionId = args[0];
    std::string format = "markdown";
    std::string outPath;
    for (std::size_t i = 1; i < args.size();) {
        if (auto value = takeFlagValue(args, i, "--format")) {
            format = *value;
            continue;
        }
        if (auto value = takeFlagValue(args, i, "--out")) {
            outPath = *value;
            continue;
        }
        return fail(Error{"invalid_args", "unknown export option " + args[i]});
    }
    if (format == "md") format = "markdown";
    auto result = submitCommand(host, "export",
                                objectOf({{"session", Json(sessionId)}, {"format", Json(format)}}));
    if (!result) return fail(result.error());
    if (outPath.empty()) {
        std::cout << canonical(*result) << "\n";
        return 0;
    }
    const Json *content = result->find("content");
    if (content == nullptr || !content->isString()) {
        return fail(Error{"io_error", "export content missing"});
    }
    auto written = thinking::kernel::writeAtomicFile(outPath, content->asString());
    if (!written) return fail(written.error());
    std::cout << outPath << "\n";
    return 0;
}

int commandHost(HostOptions options) {
    auto host = Host::create(std::move(options));
    if (!host) return fail(host.error());
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        Json response;
        auto parsed = parseJson(line);
        if (!parsed) {
            response = thinking::runtime::makeErrorResponse(
                0, Error{"invalid_command", "invalid JSON command line"});
        } else {
            auto envelope = thinking::runtime::parseCommandEnvelope(*parsed);
            if (!envelope) {
                response = thinking::runtime::makeErrorResponse(0, envelope.error());
            } else {
                auto result = (*host)->submit(*envelope);
                response = result
                               ? thinking::runtime::makeResponse(envelope->id, *result)
                               : thinking::runtime::makeErrorResponse(envelope->id, result.error());
            }
        }
        std::cout << canonical(response) << "\n";
        auto events = (*host)->poll(64, 0);
        if (events) {
            for (const auto &event : *events) std::cout << canonical(event) << "\n";
        }
        std::cout.flush();
    }
    auto stopped = (*host)->shutdown();
    if (!stopped) return fail(stopped.error());
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc > 0 ? argc - 1 : 0));
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    GlobalOptions options = parseGlobalOptions(args);
    if (args.empty()) {
        std::cerr << "usage: thinking_cli [global flags] <command> ...\n";
        return 2;
    }
    const std::string command = args[0];
    args.erase(args.begin());
    if (command == "version") {
        std::cout << THINKING_VERSION << "\n";
        return 0;
    }
    if (command == "host") return commandHost(std::move(options.host));
    auto hostResult = Host::create(std::move(options.host));
    if (!hostResult) return fail(hostResult.error());
    Host &host = **hostResult;
    const HostOptions optionsCopy = host.options();
    if (command == "new") return commandNew(host, std::move(args));
    if (command == "list") return commandList(host, args);
    if (command == "fork") return commandFork(host, std::move(args));
    if (command == "rename") return commandRename(host, std::move(args));
    if (command == "archive") return commandArchive(host, std::move(args));
    if (command == "show") return commandShow(optionsCopy, std::move(args));
    if (command == "fold") return commandFold(optionsCopy, args);
    if (command == "view") return commandView(host, std::move(args));
    if (command == "prompt") return commandPrompt(host, std::move(args));
    if (command == "watch") return commandWatch(host, args);
    if (command == "export") return commandExport(host, std::move(args));
    std::cerr << "unknown command: " << command << "\n";
    return 2;
}
