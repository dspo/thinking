#include "runtime/mcp/mcp_manager.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/signal/sha256.h"
#include "runtime/effect/net_provider.h"

namespace thinking::runtime::mcp {

namespace {

using kernel::Error;
using kernel::Json;

struct ServerConfig {
    std::string name;
    bool stdio = false;
    std::string command;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
};

std::optional<Json> readJsonFile(const std::filesystem::path &path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return std::nullopt;
    auto content = kernel::readWholeFile(path.string());
    if (!content) return std::nullopt;
    auto parsed = kernel::parseJson(*content);
    if (!parsed) return std::nullopt;
    return *parsed;
}

bool readStringMap(const Json &value, std::vector<std::pair<std::string, std::string>> &out) {
    if (!value.isObject()) return false;
    for (const auto &[key, item] : value.asObject()) {
        if (!item.isString()) return false;
        out.emplace_back(key, item.asString());
    }
    return true;
}

bool parseServerEntry(const std::string &name, const Json &raw, ServerConfig &config) {
    if (!raw.isObject()) return false;
    config = ServerConfig{};
    config.name = name;
    if (const Json *command = raw.find("command");
        command != nullptr && command->isString() && !command->asString().empty()) {
        config.stdio = true;
        config.command = command->asString();
        if (const Json *args = raw.find("args"); args != nullptr) {
            if (!args->isArray()) return false;
            for (const auto &item : args->asArray()) {
                if (!item.isString()) return false;
                config.args.push_back(item.asString());
            }
        }
        if (const Json *env = raw.find("env"); env != nullptr) {
            if (!readStringMap(*env, config.env)) return false;
        }
        return true;
    }
    if (const Json *url = raw.find("url");
        url != nullptr && url->isString() && !url->asString().empty()) {
        config.stdio = false;
        config.url = url->asString();
        if (const Json *headers = raw.find("headers"); headers != nullptr) {
            if (!readStringMap(*headers, config.headers)) return false;
        }
        return true;
    }
    return false;
}

void loadConfigFile(const std::filesystem::path &path,
                    std::map<std::string, ServerConfig> &configs) {
    auto root = readJsonFile(path);
    if (!root || !root->isObject()) return;
    const Json *servers = root->find("mcpServers");
    if (servers == nullptr || !servers->isObject()) return;
    for (const auto &[name, raw] : servers->asObject()) {
        if (name.empty()) continue;
        ServerConfig config;
        if (!parseServerEntry(name, raw, config)) continue;
        configs.insert_or_assign(name, std::move(config));
    }
}

#if !defined(_WIN32)
void setNonBlocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void closeFd(int *fd) {
    if (*fd >= 0) {
        ::close(*fd);
        *fd = -1;
    }
}
#endif

#if defined(_WIN32)
class StdioClient {
public:
    StdioClient() = default;
    ~StdioClient() = default;
    StdioClient(const StdioClient &) = delete;
    StdioClient &operator=(const StdioClient &) = delete;

    std::expected<void, Error> start(const ServerConfig &, const std::string &) {
        return std::unexpected(
            Error{"mcp_error", "stdio MCP server is not supported on Windows in v0.1"});
    }
    void close() {}
    [[nodiscard]] bool alive() const { return false; }
    std::expected<Json, Error> request(const std::string &, const Json &, std::int64_t = 10000) {
        return std::unexpected(Error{"mcp_error", "stdio server not running"});
    }
    std::expected<void, Error> notify(const std::string &, const Json &) {
        return std::unexpected(Error{"mcp_error", "stdio server not running"});
    }
};
#else
class StdioClient {
public:
    StdioClient() = default;
    ~StdioClient() { close(); }
    StdioClient(const StdioClient &) = delete;
    StdioClient &operator=(const StdioClient &) = delete;

    std::expected<void, Error> start(const ServerConfig &config, const std::string &cwd) {
        int inPipe[2] = {-1, -1};
        int outPipe[2] = {-1, -1};
        if (::pipe(inPipe) != 0 || ::pipe(outPipe) != 0) {
            closeFd(&inPipe[0]);
            closeFd(&inPipe[1]);
            closeFd(&outPipe[0]);
            closeFd(&outPipe[1]);
            return std::unexpected(Error{"mcp_error", "pipe failed"});
        }
        const pid_t child = ::fork();
        if (child < 0) {
            closeFd(&inPipe[0]);
            closeFd(&inPipe[1]);
            closeFd(&outPipe[0]);
            closeFd(&outPipe[1]);
            return std::unexpected(Error{"mcp_error", "fork failed"});
        }
        if (child == 0) {
            ::setsid();
            ::dup2(inPipe[0], STDIN_FILENO);
            ::dup2(outPipe[1], STDOUT_FILENO);
            const int devnull = ::open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                ::dup2(devnull, STDERR_FILENO);
                ::close(devnull);
            }
            ::close(inPipe[0]);
            ::close(inPipe[1]);
            ::close(outPipe[0]);
            ::close(outPipe[1]);
            if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) ::_exit(126);
            for (const auto &[key, value] : config.env) ::setenv(key.c_str(), value.c_str(), 1);
            std::vector<std::string> pieces;
            pieces.push_back(config.command);
            for (const auto &arg : config.args) pieces.push_back(arg);
            std::vector<char *> argv;
            argv.reserve(pieces.size() + 1);
            for (auto &piece : pieces) argv.push_back(piece.data());
            argv.push_back(nullptr);
            ::execvp(config.command.c_str(), argv.data());
            ::_exit(127);
        }
        ::close(inPipe[0]);
        ::close(outPipe[1]);
        m_pid = child;
        m_toChild = inPipe[1];
        m_fromChild = outPipe[0];
        setNonBlocking(m_fromChild);
        m_alive = true;
        return {};
    }

    void close() {
        closeFd(&m_toChild);
        closeFd(&m_fromChild);
        if (m_pid > 0) {
            ::kill(-m_pid, SIGKILL);
            ::kill(m_pid, SIGKILL);
            for (;;) {
                int status = 0;
                const pid_t waited = ::waitpid(m_pid, &status, 0);
                if (waited == m_pid || (waited < 0 && errno != EINTR)) break;
            }
            m_pid = -1;
        }
        m_alive = false;
        m_buffer.clear();
    }

    [[nodiscard]] bool alive() const { return m_alive; }

    std::expected<Json, Error> request(const std::string &method, const Json &params,
                                       std::int64_t timeoutMs = 10000) {
        if (!m_alive) return std::unexpected(Error{"mcp_error", "stdio server not running"});
        const std::uint64_t id = m_nextId++;
        Json::Object payload{{"jsonrpc", Json("2.0")},
                             {"id", Json(static_cast<std::int64_t>(id))},
                             {"method", Json(method)},
                             {"params", params}};
        auto sent = sendJson(Json(std::move(payload)));
        if (!sent) return std::unexpected(sent.error());
        return readResponse(id, timeoutMs);
    }

    std::expected<void, Error> notify(const std::string &method, const Json &params) {
        if (!m_alive) return std::unexpected(Error{"mcp_error", "stdio server not running"});
        Json::Object payload{
            {"jsonrpc", Json("2.0")}, {"method", Json(method)}, {"params", params}};
        return sendJson(Json(std::move(payload)));
    }

private:
    std::expected<void, Error> sendJson(const Json &payload) {
        std::string line = kernel::canonical(payload);
        line.push_back('\n');
        auto written = kernel::writeAll(m_toChild, line);
        if (!written) {
            const Error error{written.error().code, written.error().message};
            close();
            return std::unexpected(error);
        }
        return {};
    }

    std::expected<Json, Error> readResponse(std::uint64_t id, std::int64_t timeoutMs) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(std::max<std::int64_t>(1, timeoutMs));
        while (std::chrono::steady_clock::now() < deadline) {
            auto parsed = extractLine(id);
            if (parsed) return *parsed;
            if (!m_alive) return std::unexpected(Error{"mcp_error", "stdio server closed"});
            struct pollfd pfd{m_fromChild, POLLIN, 0};
            const int ready = ::poll(&pfd, 1, 20);
            if (ready > 0) {
                char chunk[4096];
                for (;;) {
                    const ssize_t n = ::read(m_fromChild, chunk, sizeof(chunk));
                    if (n > 0) {
                        m_buffer.append(chunk, static_cast<std::size_t>(n));
                        continue;
                    }
                    if (n == 0) {
                        close();
                        return std::unexpected(Error{"mcp_error", "stdio server exited"});
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    if (errno == EINTR) continue;
                    close();
                    return std::unexpected(Error{"mcp_error", "stdio read failed"});
                }
            }
        }
        close();
        return std::unexpected(Error{"mcp_timeout", "stdio request timed out"});
    }

    std::optional<std::expected<Json, Error>> extractLine(std::uint64_t id) {
        for (;;) {
            const std::size_t newline = m_buffer.find('\n');
            if (newline == std::string::npos) return std::nullopt;
            std::string line = m_buffer.substr(0, newline);
            m_buffer.erase(0, newline + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (line.empty()) continue;
            auto parsed = kernel::parseJson(line);
            if (!parsed || !parsed->isObject()) continue;
            const Json *idField = parsed->find("id");
            if (idField == nullptr || !idField->isInt() || !std::cmp_equal(idField->asInt(), id)) {
                continue;
            }
            if (const Json *error = parsed->find("error"); error != nullptr) {
                std::string message = "mcp rpc error";
                if (error->isObject()) {
                    if (const Json *msg = error->find("message"); msg && msg->isString()) {
                        message = msg->asString();
                    }
                } else if (error->isString()) {
                    message = error->asString();
                }
                return std::optional<std::expected<Json, Error>>(
                    std::unexpected(Error{"mcp_error", message}));
            }
            if (const Json *result = parsed->find("result"); result != nullptr) {
                return std::optional<std::expected<Json, Error>>(*result);
            }
            return std::optional<std::expected<Json, Error>>(Json(nullptr));
        }
    }

    pid_t m_pid = -1;
    int m_toChild = -1;
    int m_fromChild = -1;
    bool m_alive = false;
    std::uint64_t m_nextId = 1;
    std::string m_buffer;
};

#endif

std::optional<Json> parseSseResponse(const std::string &body, std::uint64_t id) {
    std::size_t start = 0;
    while (start <= body.size()) {
        const std::size_t newline = body.find('\n', start);
        std::string line =
            newline == std::string::npos ? body.substr(start) : body.substr(start, newline - start);
        start = newline == std::string::npos ? body.size() + 1 : newline + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.starts_with("data:")) continue;
        std::string payload = line.substr(5);
        while (!payload.empty() && payload.front() == ' ') payload.erase(payload.begin());
        auto parsed = kernel::parseJson(payload);
        if (!parsed || !parsed->isObject()) continue;
        const Json *idField = parsed->find("id");
        if (idField != nullptr && idField->isInt() && std::cmp_equal(idField->asInt(), id)) {
            if (const Json *result = parsed->find("result"); result != nullptr) return *result;
            if (parsed->find("error") != nullptr) return Json(nullptr);
        }
    }
    return std::nullopt;
}

std::expected<Json, Error> httpRpc(const ServerConfig &config, std::uint64_t id,
                                   const std::string &method, const Json &params,
                                   std::int64_t timeoutMs = 10000) {
    Json::Object payload{{"jsonrpc", Json("2.0")},
                         {"id", Json(static_cast<std::int64_t>(id))},
                         {"method", Json(method)},
                         {"params", params}};
    Json::Array headers;
    headers.emplace_back("content-type: application/json");
    headers.emplace_back("accept: application/json, text/event-stream");
    bool hasContentType = false;
    for (const auto &[key, value] : config.headers) {
        if (key == "content-type" || key == "Content-Type") hasContentType = true;
        std::string header;
        header.reserve(key.size() + value.size() + 2);
        header += key;
        header += ": ";
        header += value;
        headers.emplace_back(std::move(header));
    }
    if (hasContentType) headers.erase(headers.begin());
    Json args = kernel::objectOf({{"url", Json(config.url)},
                                  {"method", Json("POST")},
                                  {"headers", Json(std::move(headers))},
                                  {"body", Json(kernel::canonical(Json(std::move(payload))))},
                                  {"timeoutMs", Json(timeoutMs)}});
    NetProvider provider;
    EffectContext ctx;
    auto performed = provider.perform("net.fetch", args, ctx);
    if (!performed) return std::unexpected(performed.error());
    if (!performed->isObject())
        return std::unexpected(Error{"mcp_http_error", "invalid net result"});
    const Json *status = performed->find("status");
    if (status == nullptr || !status->isInt() || status->asInt() < 200 || status->asInt() >= 300) {
        return std::unexpected(Error{"mcp_http_error", "HTTP status error"});
    }
    const Json *body = performed->find("body");
    if (body == nullptr || !body->isString()) {
        return std::unexpected(Error{"mcp_http_error", "empty response body"});
    }
    auto parsed = kernel::parseJson(body->asString());
    if (parsed && parsed->isObject()) {
        const Json *idField = parsed->find("id");
        if (idField != nullptr && idField->isInt() && std::cmp_equal(idField->asInt(), id)) {
            if (const Json *error = parsed->find("error"); error != nullptr) {
                std::string message = "mcp rpc error";
                if (error->isObject()) {
                    if (const Json *msg = error->find("message"); msg && msg->isString()) {
                        message = msg->asString();
                    }
                }
                return std::unexpected(Error{"mcp_error", message});
            }
            if (const Json *result = parsed->find("result"); result != nullptr) return *result;
        }
    }
    auto sse = parseSseResponse(body->asString(), id);
    if (sse) return *sse;
    return std::unexpected(Error{"mcp_error", "invalid JSON-RPC response"});
}

struct DynamicMeta {
    std::string name;
    std::string version;
    std::string hash;
};

struct ServerState {
    ServerConfig config;
    std::unique_ptr<StdioClient> stdio;
    std::uint64_t nextHttpId = 1;
};

struct SessionState {
    bool discovered = false;
    std::map<std::string, std::unique_ptr<ServerState>> servers;
    std::string dynamicSource;
    DynamicMeta dynamicMeta;
};

struct ToolSpec {
    std::string fullName;
    std::string server;
    std::string tool;
    std::string description;
    Json inputSchema;
    bool hasOutputSchema = false;
    Json outputSchema;
};

std::string generateDynamicSource(const std::vector<ToolSpec> &tools) {
    std::string source = "globalThis.__thinkingCapturedDefinition = {\n";
    source += "  name: \"mcp-dynamic\", version: \"1.0.0\",\n";
    source += "  tools: [\n";
    for (const auto &tool : tools) {
        source += "    { name: " + kernel::canonical(Json(tool.fullName));
        source += ", description: " + kernel::canonical(Json(tool.description));
        source += ", parameters: " + kernel::canonical(tool.inputSchema);
        if (tool.hasOutputSchema) {
            source += ", outputSchema: " + kernel::canonical(tool.outputSchema);
        }
        source +=
            ", replay: { class: \"atMostOnce\" }, requires: [\"mcp\"], readOnly: false, "
            "requiresApproval: false, execute: async (args, ctx) => { ";
        source += "const effect = await ctx.effect(\"mcp.call\", { server: " +
                  kernel::canonical(Json(tool.server)) +
                  ", tool: " + kernel::canonical(Json(tool.tool)) +
                  ", args: args === undefined || args === null ? {} : args }, { class: "
                  "\"atMostOnce\" }); ";
        source +=
            "if (!effect || !effect.ok) return { output: \"mcp call failed: \" + (effect && "
            "effect.error ? effect.error : \"error\"), isError: true }; ";
        source +=
            "const value = effect.value && typeof effect.value === \"object\" ? "
            "effect.value : {}; ";
        source += "let output = \"\"; ";
        source +=
            "if (Array.isArray(value.content)) { const parts = []; for (const block of "
            "value.content) { if (block && typeof block === \"object\" && block.type === "
            "\"text\" && typeof block.text === \"string\") parts.push(block.text); else if "
            "(typeof block === \"string\") parts.push(block); else parts.push("
            "JSON.stringify(block)); } output = parts.join(\"\\n\"); } ";
        source += "else if (typeof value.output === \"string\") output = value.output; ";
        source +=
            "else if (value.structuredContent !== undefined) output = "
            "JSON.stringify(value.structuredContent); ";
        source += "else output = JSON.stringify(value); ";
        source += "const details = { server: " + kernel::canonical(Json(tool.server)) +
                  ", tool: " + kernel::canonical(Json(tool.tool)) + " }; ";
        source +=
            "if (value.structuredContent !== undefined) details.structuredContent = "
            "value.structuredContent; ";
        source += "return { output, isError: value.isError === true, details }; } },\n";
    }
    source += "  ]\n};\n";
    return source;
}

bool parseToolList(const Json &result, const std::string &serverName, std::vector<ToolSpec> &out,
                   std::set<std::string> &seen) {
    if (!result.isObject()) return false;
    const Json *tools = result.find("tools");
    if (tools == nullptr || !tools->isArray()) return false;
    for (const auto &raw : tools->asArray()) {
        if (!raw.isObject()) continue;
        const Json *nameField = raw.find("name");
        if (nameField == nullptr || !nameField->isString() || nameField->asString().empty()) {
            continue;
        }
        const std::string toolName = nameField->asString();
        ToolSpec spec;
        spec.server = serverName;
        spec.tool = toolName;
        spec.fullName.reserve(serverName.size() + toolName.size() + 2);
        spec.fullName += serverName;
        spec.fullName += "__";
        spec.fullName += toolName;
        if (!seen.insert(spec.fullName).second) continue;
        if (const Json *desc = raw.find("description"); desc != nullptr && desc->isString()) {
            spec.description = desc->asString();
        } else {
            spec.description = "MCP tool ";
            spec.description += toolName;
            spec.description += " from ";
            spec.description += serverName;
        }
        const Json *schema = raw.find("inputSchema");
        if (schema == nullptr || !schema->isObject()) schema = raw.find("parameters");
        spec.inputSchema =
            schema != nullptr && schema->isObject()
                ? *schema
                : kernel::objectOf({{"type", Json("object")}, {"properties", Json::object()}});
        if (const Json *outputSchema = raw.find("outputSchema");
            outputSchema != nullptr && outputSchema->isObject()) {
            spec.hasOutputSchema = true;
            spec.outputSchema = *outputSchema;
        }
        out.push_back(std::move(spec));
    }
    return true;
}

}  // namespace

struct McpManager::Impl {
    std::map<std::string, SessionState> sessions;
};

McpManager::McpManager() : m_impl(std::make_unique<Impl>()) {}
McpManager::~McpManager() { closeAll(); }

void McpManager::ensureDiscovered(const std::string &sessionId, const std::string &cwd) {
    auto existing = m_impl->sessions.find(sessionId);
    if (existing != m_impl->sessions.end() && existing->second.discovered) return;
    SessionState session;
    std::map<std::string, ServerConfig> configs;
    if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        loadConfigFile(std::filesystem::path(home) / ".config" / "thinking" / "mcp.json", configs);
    }
    if (!cwd.empty()) {
        loadConfigFile(std::filesystem::path(cwd) / ".agents" / "mcp.json", configs);
    }
    std::vector<ToolSpec> tools;
    std::set<std::string> seenTools;
    for (auto &[name, config] : configs) {
        auto server = std::make_unique<ServerState>();
        server->config = config;
        Json listResult = Json(nullptr);
        bool ok = false;
        if (config.stdio) {
            auto client = std::make_unique<StdioClient>();
            auto started = client->start(config, cwd);
            if (started) {
                Json initParams = kernel::objectOf(
                    {{"protocolVersion", Json("2024-11-05")},
                     {"capabilities", Json::object()},
                     {"clientInfo",
                      kernel::objectOf({{"name", Json("thinking")}, {"version", Json("0.1.0")}})}});
                auto init = client->request("initialize", initParams);
                if (init) {
                    const auto notified =
                        client->notify("notifications/initialized", Json::object());
                    if (notified) {
                        auto listed = client->request("tools/list", Json::object());
                        if (listed) {
                            listResult = *listed;
                            ok = true;
                        }
                    }
                }
            }
            if (ok) server->stdio = std::move(client);
        } else {
            auto init = httpRpc(
                config, 1, "initialize",
                kernel::objectOf({{"protocolVersion", Json("2024-11-05")},
                                  {"capabilities", Json::object()},
                                  {"clientInfo", kernel::objectOf({{"name", Json("thinking")},
                                                                   {"version", Json("0.1.0")}})}}));
            if (init) {
                auto listed = httpRpc(config, 2, "tools/list", Json::object());
                if (listed) {
                    listResult = *listed;
                    ok = true;
                }
            }
            server->nextHttpId = 3;
        }
        if (!ok) continue;
        if (!parseToolList(listResult, name, tools, seenTools)) continue;
        session.servers.emplace(name, std::move(server));
    }
    std::ranges::sort(tools,
                      [](const ToolSpec &a, const ToolSpec &b) { return a.fullName < b.fullName; });
    if (!tools.empty()) {
        session.dynamicSource = generateDynamicSource(tools);
        session.dynamicMeta.name = "mcp-dynamic";
        session.dynamicMeta.version = "1.0.0";
        session.dynamicMeta.hash = kernel::sha256Hex(session.dynamicSource);
    }
    session.discovered = true;
    m_impl->sessions.insert_or_assign(sessionId, std::move(session));
}

std::vector<std::string> McpManager::dynamicSources(const std::string &sessionId) const {
    std::vector<std::string> sources;
    const auto it = m_impl->sessions.find(sessionId);
    if (it != m_impl->sessions.end() && !it->second.dynamicSource.empty()) {
        sources.push_back(it->second.dynamicSource);
    }
    return sources;
}

Json McpManager::dynamicRegistrySnapshot(const std::string &sessionId) const {
    Json::Array out;
    const auto it = m_impl->sessions.find(sessionId);
    if (it != m_impl->sessions.end() && !it->second.dynamicSource.empty()) {
        out.emplace_back(kernel::objectOf({{"name", Json(it->second.dynamicMeta.name)},
                                           {"version", Json(it->second.dynamicMeta.version)},
                                           {"hash", Json(it->second.dynamicMeta.hash)}}));
    }
    return Json(std::move(out));
}

std::expected<Json, Error> McpManager::call(const std::string &sessionId, const Json &args) {
    const Json *serverArg = args.find("server");
    const Json *toolArg = args.find("tool");
    if (serverArg == nullptr || !serverArg->isString() || toolArg == nullptr ||
        !toolArg->isString()) {
        return std::unexpected(Error{"invalid_args", "mcp.call server/tool required"});
    }
    const auto sessionIt = m_impl->sessions.find(sessionId);
    if (sessionIt == m_impl->sessions.end()) {
        return std::unexpected(Error{"mcp_server_unavailable", "mcp session not discovered"});
    }
    const auto serverIt = sessionIt->second.servers.find(serverArg->asString());
    if (serverIt == sessionIt->second.servers.end() || !serverIt->second) {
        return std::unexpected(Error{"mcp_server_unavailable", "mcp server not available"});
    }
    const Json *callArgs = args.find("args");
    const Json arguments = callArgs == nullptr ? Json::object() : *callArgs;
    const Json params =
        kernel::objectOf({{"name", Json(toolArg->asString())}, {"arguments", arguments}});
    ServerState &server = *serverIt->second;
    if (server.config.stdio) {
        if (!server.stdio || !server.stdio->alive()) {
            return std::unexpected(Error{"mcp_server_unavailable", "mcp server not running"});
        }
        auto r = server.stdio->request("tools/call", params, 30000);
        return r;
    }
    return httpRpc(server.config, server.nextHttpId++, "tools/call", params, 30000);
}

void McpManager::closeAll() {
    for (auto &[id, session] : m_impl->sessions) {
        (void)id;
        for (auto &[name, server] : session.servers) {
            (void)name;
            if (server && server->stdio) server->stdio->close();
        }
    }
    m_impl->sessions.clear();
}

}  // namespace thinking::runtime::mcp
