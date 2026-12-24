#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/signal/sha256.h"
#include "support/timeout.h"
#include "thinking/host.h"
#include "thinking/session.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::SessionStore;
using thinking::kernel::arrayOf;
using thinking::kernel::canonical;
using thinking::kernel::DocOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::sha256Hex;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string sseEvent(const std::string &event, const std::string &data) {
    return "event: " + event + "\ndata: " + data + "\n\n";
}

static std::string textStream(const std::string &text) {
    return sseEvent(
               "message_start",
               R"({"type":"message_start","message":{"id":"msg_text","model":"mock-model","usage":{"input_tokens":5,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
           sseEvent(
               "content_block_start",
               R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})") +
           sseEvent(
               "content_block_delta",
               std::string(
                   R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":")") +
                   text + R"("}})") +
           sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
           sseEvent(
               "message_delta",
               R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":2}})") +
           sseEvent("message_stop", R"({"type":"message_stop"})");
}

static std::string escapeJsonString(const std::string &text) {
    std::string out;
    for (const char c : text) {
        if (c == '\\' || c == '"') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

static std::string toolStream(const std::string &callId, const std::string &name,
                              const std::string &path) {
    const std::string partial = R"({"path":")" + path + R"("})";
    return sseEvent(
               "message_start",
               R"({"type":"message_start","message":{"id":"msg_tool","model":"mock-model","usage":{"input_tokens":6,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
           sseEvent(
               "content_block_start",
               std::string(
                   R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":")") +
                   callId + R"(","name":")" + name + R"(","input":{}}})") +
           sseEvent(
               "content_block_delta",
               std::string(
                   R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":")") +
                   escapeJsonString(partial) + R"("}})") +
           sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
           sseEvent(
               "message_delta",
               R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":3}})") +
           sseEvent("message_stop", R"({"type":"message_stop"})");
}

class MockSseServer {
public:
    MockSseServer() : listenFd(::socket(AF_INET, SOCK_STREAM, 0)) {
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
              "prompt.mock.bind");
        ::listen(listenFd, 16);
        socklen_t len = sizeof(addr);
        ::getsockname(listenFd, reinterpret_cast<sockaddr *>(&addr), &len);
        port = ntohs(addr.sin_port);
        thread = std::thread([this] { acceptLoop(); });
    }

    ~MockSseServer() {
        stop.store(true);
        if (listenFd >= 0) ::close(listenFd);
        if (thread.joinable()) thread.join();
        std::vector<std::thread> toJoin;
        {
            std::scoped_lock lock(clientsMutex);
            toJoin.swap(clients);
        }
        for (auto &client : toJoin) {
            if (client.joinable()) client.join();
        }
    }

    std::string url(const std::string &path) const {
        return "http://127.0.0.1:" + std::to_string(port) + path;
    }

    std::vector<std::string> bodies(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = bodiesMap.find(path);
        return it == bodiesMap.end() ? std::vector<std::string>{} : it->second;
    }

    int summaryHits(const std::string &path) {
        std::scoped_lock lock(mutex);
        const auto it = summaryMap.find(path);
        return it == summaryMap.end() ? 0 : it->second;
    }

private:
    static void sendAll(int fd, const std::string &data) {
        std::size_t sent = 0;
        while (sent < data.size()) {
            const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
            if (n <= 0) return;
            sent += static_cast<std::size_t>(n);
        }
    }

    void acceptLoop() {
        while (!stop.load()) {
            pollfd pfd{listenFd, POLLIN, 0};
            if (::poll(&pfd, 1, 20) <= 0) continue;
            const int fd = ::accept(listenFd, nullptr, nullptr);
            if (fd < 0) continue;
            std::scoped_lock lock(clientsMutex);
            clients.emplace_back([this, fd] {
                handleConnection(fd);
                ::close(fd);
            });
        }
    }

    void handleConnection(int fd) {
        std::string buffer;
        char chunk[4096];
        while (!buffer.contains("\r\n\r\n")) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) return;
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        const std::size_t headerEnd = buffer.find("\r\n\r\n") + 4;
        const std::size_t sp1 = buffer.find(' ');
        const std::size_t sp2 =
            sp1 == std::string::npos ? std::string::npos : buffer.find(' ', sp1 + 1);
        const std::string path = sp1 == std::string::npos || sp2 == std::string::npos
                                     ? "/"
                                     : buffer.substr(sp1 + 1, sp2 - sp1 - 1);
        std::size_t contentLength = 0;
        std::string lower = buffer.substr(0, headerEnd);
        for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const std::size_t clPos = lower.find("content-length:");
        if (clPos != std::string::npos) {
            contentLength = static_cast<std::size_t>(std::stoull(buffer.substr(clPos + 15)));
        }
        while (buffer.size() < headerEnd + contentLength) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        const std::string body =
            buffer.size() >= headerEnd ? buffer.substr(headerEnd, contentLength) : "";
        const bool isSummary =
            body.contains("You compress conversations into structured summaries");
        std::size_t hit = 0;
        {
            std::scoped_lock lock(mutex);
            auto &list = bodiesMap[path];
            list.push_back(body);
            hit = list.size();
            if (isSummary) summaryMap[path] += 1;
        }
        std::string stream;
        if (path == "/v1/delta") {
            stream = hit == 1 ? toolStream("call_gate_1", "MockGateWrite", "/x")
                              : textStream("answer delta");
        } else if (path == "/v1/promptcompact") {
            stream = textStream(isSummary ? "SUMMARY" : "final after compact");
        } else if (path == "/v1/prompt") {
            stream = textStream("answer prompt");
        } else {
            stream = textStream("unexpected");
        }
        sendAll(fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
        for (std::size_t pos = 0; pos < stream.size(); pos += 41) {
            sendAll(fd, stream.substr(pos, 41));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::mutex mutex;
    std::map<std::string, std::vector<std::string>> bodiesMap;
    std::map<std::string, int> summaryMap;
};

static std::string manifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

static std::unique_ptr<Host> makeHost(const std::string &root, const std::string &extDir = "") {
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = manifestPath();
    if (!extDir.empty()) options.extensionsDir = extDir;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    if (!host) {
        check(false, "prompt.host_create");
        std::printf("host error: %s\n", host.error().message.c_str());
        return nullptr;
    }
    return std::move(*host);
}

static std::string createIdleSession(const std::string &root, const std::string &cwd) {
    auto host = makeHost(root);
    if (!host) return "";
    auto created = host->submit(CommandEnvelope{1, "createSession",
                                                objectOf({{"cwd", Json(cwd)},
                                                          {"title", Json("Prompt Test")},
                                                          {"model", Json("mock-model")},
                                                          {"provider", Json("mock")}})});
    if (!created) {
        check(false, "prompt.create_session");
        return "";
    }
    const std::string sessionId = created->find("sessionId")->asString();
    check(host->shutdown().has_value(), "prompt.setup_shutdown");
    return sessionId;
}

static bool pollLiveIdle(Host &host, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 20);
        if (!events) return false;
        for (const auto &event : *events) {
            if (event.find("type") == nullptr || event.find("type")->asString() != "view.commit") {
                continue;
            }
            const Json *docs = event.find("docs");
            if (docs == nullptr || !docs->isArray()) continue;
            for (const auto &change : docs->asArray()) {
                if (change.find("name") == nullptr || change.find("name")->asString() != "live") {
                    continue;
                }
                const Json *value = change.find("value");
                if (value != nullptr && value->isObject() && value->find("status") != nullptr &&
                    value->find("status")->asString() == "idle" &&
                    (value->find("runId") == nullptr || value->find("runId")->isNull())) {
                    return true;
                }
            }
        }
    }
    return false;
}

static Json docOf(const thinking::kernel::SessionState &state, const std::string &name) {
    const auto it = state.docs.find(name);
    return it == state.docs.end() ? Json(nullptr) : it->second.value;
}

static void writeFile(const std::string &path, const std::string &content) {
    const auto written = thinking::kernel::writeAtomicFile(path, content);
    check(written.has_value(), ("prompt.write." + path).c_str());
}

static void writeLlmDoc(const std::string &root, const std::string &sessionId,
                        const std::string &url, Json extra = Json::object()) {
    SessionStore store(root);
    auto session = store.openWritable(sessionId);
    if (!session) {
        check(false, "prompt.open_writable");
        return;
    }
    auto committed = session->commit(
        {Op{DocOp{"x.generation.llm", 1,
                  objectOf({{"url", Json(url)}, {"wire", Json("anthropic-messages")}})}},
         Op{DocOp{"x.compaction", 1, std::move(extra)}}});
    check(committed.has_value(), "prompt.write_llm_doc");
}

static std::vector<Json> sectionsOf(const Json &promptDoc) {
    if (!promptDoc.isObject() || promptDoc.find("sections") == nullptr ||
        !promptDoc.find("sections")->isArray()) {
        return {};
    }
    return promptDoc.find("sections")->asArray();
}

static std::vector<std::string> sectionNames(const Json &promptDoc) {
    std::vector<std::string> names;
    for (const auto &section : sectionsOf(promptDoc)) {
        if (section.isObject() && section.find("name") != nullptr) {
            names.push_back(section.find("name")->asString());
        }
    }
    return names;
}

static void testPromptAssemblyAndDeterminism(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-prompt-main";
    std::filesystem::remove_all(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string work = baseStr + "/work";
    const std::string extraDir = baseStr + "/other";
    const std::string root = baseStr + "/sessions";
    std::filesystem::create_directories(work + "/.agents/skills/a-skill");
    std::filesystem::create_directories(work + "/.agents/skills/b-skill");
    std::filesystem::create_directories(extraDir);
    writeFile(work + "/AGENTS.md", "Repo rule A");
    writeFile(work + "/AGENTS.extra.md", "Repo rule extra");
    writeFile(extraDir + "/AGENTS.md", "Other dir rule");
    writeFile(work + "/.agents/skills/a-skill/SKILL.md",
              "---\nname: alpha\ndescription: Alpha skill\n---\nDo alpha.");
    writeFile(work + "/.agents/skills/b-skill/SKILL.md",
              "---\nname: beta\ndescription: Beta skill\n---\nDo beta.");

    std::vector<Json> promptDocs;
    for (int run = 0; run < 2; ++run) {
        const std::string sessionId = createIdleSession(root, work);
        if (sessionId.empty()) return;
        SessionStore store(root);
        {
            auto session = store.openWritable(sessionId);
            if (!session) return;
            auto metaIt = session->state().docs.find("meta");
            Json meta =
                metaIt != session->state().docs.end() ? metaIt->second.value : Json::object();
            meta.asObject().insert_or_assign("projectDirs", arrayOf({Json(extraDir)}));
            Json agent = Json::object();
            if (const auto agentIt = session->state().docs.find("agent");
                agentIt != session->state().docs.end()) {
                agent = agentIt->second.value;
            }
            agent.asObject().insert_or_assign("systemPromptAppend", Json("CUSTOM ADDENDUM"));
            auto committed = session->commit(
                {Op{DocOp{"meta", 1, std::move(meta)}}, Op{DocOp{"agent", 1, std::move(agent)}}});
            check(committed.has_value(), "prompt.setup_meta_agent");
            auto llmCommitted =
                session->commit({Op{DocOp{"x.generation.llm", 1,
                                          objectOf({{"url", Json(server.url("/v1/prompt"))},
                                                    {"wire", Json("anthropic-messages")}})}}});
            check(llmCommitted.has_value(), "prompt.setup_llm");
        }
        auto host = makeHost(root);
        if (!host) return;
        check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
                  .has_value(),
              "prompt.open_view");
        auto input = host->submit(CommandEnvelope{3, "sendInput",
                                                  objectOf({{"session", Json(sessionId)},
                                                            {"text", Json("hello prompt")},
                                                            {"mode", Json("prompt")}})});
        check(input.has_value(), "prompt.send_input");
        check(pollLiveIdle(*host, thinking::test::scaledTimeout(8000)), "prompt.finishes_idle");
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto &state = ro->state();
            const Json promptDoc = docOf(state, "prompt");
            promptDocs.push_back(promptDoc);
            const auto names = sectionNames(promptDoc);
            const std::vector<std::string> expected = {
                "preamble", "tools",      "harness",   "environment",        "project_context",
                "skills",   "discipline", "finishing", "context-management", "addendum"};
            check(names == expected, "prompt.sections_nine_order_and_addendum");
            check(sectionsOf(promptDoc).size() == expected.size() &&
                      sectionsOf(promptDoc)[4].find("origin")->asString() == "instructions" &&
                      sectionsOf(promptDoc)[5].find("origin")->asString() == "skills" &&
                      sectionsOf(promptDoc).back().find("origin")->asString() == "agent" &&
                      sectionsOf(promptDoc)[0].find("hash")->asString().size() == 16,
                  "prompt.section_origins_and_hashes");
            if (promptDoc.isObject() && promptDoc.find("tools") != nullptr) {
                const auto &tools = promptDoc.find("tools")->asArray();
                const std::vector<std::string> expectedTools = {
                    "Bash",       "Edit",      "Glob",      "Grep",     "Ls",
                    "Read",       "Write",     "codemode",  "dispatch", "read-image",
                    "spill_read", "todo_read", "todo_write"};
                std::vector<std::string> toolNames;
                for (const auto &tool : tools) {
                    toolNames.push_back(tool.find("name")->asString());
                }
                const auto dispatchIt = std::ranges::find_if(tools, [](const Json &tool) {
                    return tool.find("name") != nullptr &&
                           tool.find("name")->asString() == "dispatch";
                });
                check(tools.size() == 13 && toolNames == expectedTools &&
                          tools[0].find("origin")->asString() == "coding" &&
                          tools[0].find("hash")->asString().size() == 16 &&
                          dispatchIt != tools.end() &&
                          dispatchIt->find("origin")->asString() == "subagent" &&
                          dispatchIt->find("hash")->asString().size() == 16,
                      "prompt.tools_doc_sorted_builtin");
            }
            // recipe 与 prompt doc hash 一致。
            const thinking::kernel::RecipeRecord *latestRecipe = nullptr;
            std::uint64_t latestSeq = 0;
            for (const auto &[id, recipe] : state.recipes) {
                (void)id;
                if (recipe.seq >= latestSeq) {
                    latestSeq = recipe.seq;
                    latestRecipe = &recipe;
                }
            }
            check(latestRecipe != nullptr, "prompt.recipe_recorded");
            if (latestRecipe != nullptr) {
                const auto &recipeSections = latestRecipe->sections.asArray();
                const auto &docSections = sectionsOf(promptDoc);
                bool sameSections = recipeSections.size() == docSections.size();
                if (sameSections) {
                    for (std::size_t i = 0; i < recipeSections.size(); ++i) {
                        if (recipeSections[i].find("name")->asString() !=
                                docSections[i].find("name")->asString() ||
                            recipeSections[i].find("hash")->asString() !=
                                docSections[i].find("hash")->asString()) {
                            sameSections = false;
                        }
                    }
                }
                const auto &recipeTools = latestRecipe->tools.asArray();
                const auto &docTools = promptDoc.find("tools")->asArray();
                bool sameTools = recipeTools.size() == docTools.size();
                if (sameTools) {
                    for (std::size_t i = 0; i < recipeTools.size(); ++i) {
                        if (recipeTools[i].find("name")->asString() !=
                                docTools[i].find("name")->asString() ||
                            recipeTools[i].find("hash")->asString() !=
                                docTools[i].find("hash")->asString()) {
                            sameTools = false;
                        }
                    }
                }
                check(sameSections && sameTools, "prompt.recipe_matches_prompt_doc_hashes");
            }
        }
        check(host->shutdown().has_value(), "prompt.shutdown");
    }
    check(promptDocs.size() == 2 && canonical(promptDocs[0]) == canonical(promptDocs[1]),
          "prompt.same_input_deterministic_sections");
    const auto bodies = server.bodies("/v1/prompt");
    check(bodies.size() == 2 && bodies[0] == bodies[1],
          "prompt.same_input_deterministic_request_body");
    if (!bodies.empty()) {
        const std::string &body = bodies[0];
        const std::size_t preamble =
            body.find("You are a thinking assistant working inside Thinking");
        const std::size_t tools = body.find("# Tools");
        const std::size_t harness = body.find("# Harness");
        const std::size_t env = body.find("# Environment");
        const std::size_t project = body.find("# Project instructions");
        const std::size_t skillAlpha = body.find("# Skill: alpha");
        const std::size_t skillBeta = body.find("# Skill: beta");
        const std::size_t discipline = body.find("# Discipline");
        const std::size_t finishing = body.find("# Finishing");
        const std::size_t contextMgmt = body.find("# Context management");
        const std::size_t addendum = body.find("CUSTOM ADDENDUM");
        check(preamble != std::string::npos && tools != std::string::npos &&
                  harness != std::string::npos && env != std::string::npos &&
                  project != std::string::npos && skillAlpha != std::string::npos &&
                  skillBeta != std::string::npos && discipline != std::string::npos &&
                  finishing != std::string::npos && contextMgmt != std::string::npos &&
                  addendum != std::string::npos && preamble < tools && tools < harness &&
                  harness < env && env < project && project < skillAlpha &&
                  skillAlpha < skillBeta && skillBeta < discipline && discipline < finishing &&
                  finishing < contextMgmt && contextMgmt < addendum,
              "prompt.body_section_order");
        check(
            body.contains("- Read: Read a file (numbered lines, head-contiguous truncation with a "
                          "resume offset).") &&
                body.contains("Codebase and user instructions are shown below. Adhere to them "
                              "closely; where they conflict with default behavior, they take "
                              "precedence."),
            "prompt.body_curated_tool_and_project_preamble");
        const std::string fileA = work + "/AGENTS.extra.md";
        const std::string fileB = work + "/AGENTS.md";
        const std::string fileC = extraDir + "/AGENTS.md";
        std::vector<std::string> sortedPaths = {fileA, fileB, fileC};
        std::ranges::sort(sortedPaths);
        const std::size_t p0 = body.find(sortedPaths[0]);
        const std::size_t p1 = body.find(sortedPaths[1]);
        const std::size_t p2 = body.find(sortedPaths[2]);
        check(p0 != std::string::npos && p1 != std::string::npos && p2 != std::string::npos &&
                  p0 < p1 && p1 < p2,
              "prompt.body_project_files_sorted");
        check(body.contains("Alpha skill") && body.contains("Beta skill") &&
                  body.contains("Do alpha.") && body.contains("Do beta."),
              "prompt.body_skills_injected");
        check(!body.contains("Subdirectory"), "prompt.sanity");
    }
    std::filesystem::remove_all(base);
}

static void testTruncationAndEmptySections(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-prompt-trunc";
    std::filesystem::remove_all(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string workBig = baseStr + "/bigwork";
    const std::string workEmpty = baseStr + "/emptywork";
    const std::string root = baseStr + "/sessions";
    std::filesystem::create_directories(workBig);
    std::filesystem::create_directories(workEmpty);
    writeFile(workBig + "/AGENTS.md", std::string(40000, 'Z'));
    {
        const std::string sessionId = createIdleSession(root, workBig);
        writeLlmDoc(root, sessionId, server.url("/v1/prompt"));
        auto host = makeHost(root);
        if (!host) return;
        check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
                  .has_value(),
              "prompt.trunc_open_view");
        check(host->submit(CommandEnvelope{3, "sendInput",
                                           objectOf({{"session", Json(sessionId)},
                                                     {"text", Json("trunc")},
                                                     {"mode", Json("prompt")}})})
                  .has_value(),
              "prompt.trunc_send");
        check(pollLiveIdle(*host, thinking::test::scaledTimeout(8000)), "prompt.trunc_idle");
        check(host->shutdown().has_value(), "prompt.trunc_shutdown");
    }
    const auto bodies = server.bodies("/v1/prompt");
    check(!bodies.empty(), "prompt.trunc_request_seen");
    if (!bodies.empty()) {
        const std::string &body = bodies.back();
        const std::string marker = "[truncated: this file exceeds the 32768 byte display cap]";
        const std::size_t pos = body.find(marker);
        check(pos != std::string::npos, "prompt.agents_truncation_marker");
        if (pos != std::string::npos) {
            const std::string zRun = std::string(32768, 'Z');
            check(body.contains(zRun) && !body.contains(std::string(32769, 'Z')),
                  "prompt.agents_truncated_at_32768_bytes");
        }
    }
    {
        const std::string sessionId = createIdleSession(root, workEmpty);
        writeLlmDoc(root, sessionId, server.url("/v1/prompt"));
        auto host = makeHost(root);
        if (!host) return;
        check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
                  .has_value(),
              "prompt.empty_open_view");
        check(host->submit(CommandEnvelope{3, "sendInput",
                                           objectOf({{"session", Json(sessionId)},
                                                     {"text", Json("empty")},
                                                     {"mode", Json("prompt")}})})
                  .has_value(),
              "prompt.empty_send");
        check(pollLiveIdle(*host, thinking::test::scaledTimeout(8000)), "prompt.empty_idle");
        SessionStore store(root);
        auto ro = store.openReadOnly(sessionId);
        if (ro) {
            const auto names = sectionNames(docOf(ro->state(), "prompt"));
            check(std::ranges::find(names, "project_context") == names.end() &&
                      std::ranges::find(names, "skills") == names.end() &&
                      std::ranges::find(names, "addendum") == names.end() &&
                      std::ranges::find(names, "preamble") != names.end() &&
                      std::ranges::find(names, "tools") != names.end(),
                  "prompt.empty_sections_omitted");
        }
        check(host->shutdown().has_value(), "prompt.empty_shutdown");
    }
    if (bodies.size() >= 2) {
        const std::string last = server.bodies("/v1/prompt").back();
        check(!last.contains("# Project instructions") && !last.contains("# Skill:"),
              "prompt.empty_body_no_project_or_skills");
    }
    std::filesystem::remove_all(base);
}

static std::string writeDeltaExtension(const std::filesystem::path &base,
                                       const std::string &sourceName, const std::string &source) {
    const auto dist = base / "dist";
    std::filesystem::create_directories(dist);
    writeFile((dist / sourceName).string(), source);
    const std::string manifest =
        canonical(Json(Json::Array{objectOf({{"name", Json("deltatools")},
                                             {"version", Json("1.0.0")},
                                             {"sha256", Json(sha256Hex(source))},
                                             {"file", Json(sourceName)}})}));
    writeFile((dist / "manifest.json").string(), manifest);
    return base.string();
}

static bool pollGate(Host &host, std::string &key, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto events = host.poll(128, 20);
        if (!events) return false;
        for (const auto &event : *events) {
            if (event.find("type") == nullptr || event.find("type")->asString() != "view.commit") {
                continue;
            }
            const Json *docs = event.find("docs");
            if (docs == nullptr || !docs->isArray()) continue;
            for (const auto &change : docs->asArray()) {
                if (change.find("name") == nullptr || change.find("name")->asString() != "live") {
                    continue;
                }
                const Json *value = change.find("value");
                if (value != nullptr && value->isObject() &&
                    value->find("pendingGate") != nullptr &&
                    value->find("pendingGate")->isObject() &&
                    value->find("pendingGate")->find("key") != nullptr) {
                    key = value->find("pendingGate")->find("key")->asString();
                    return true;
                }
            }
        }
    }
    return false;
}

static void testToolDelta(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-prompt-delta";
    std::filesystem::remove_all(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string work = baseStr + "/work";
    const std::string root = baseStr + "/sessions";
    std::filesystem::create_directories(work);
    const std::string gateTool =
        R"({ name: "MockGateWrite", description: "Gate tool.", parameters: { type: "object" }, replay: { class: "atMostOnce" }, requires: [], requiresApproval: true, execute: function () { return { output: "gate-ok" }; } })";
    const std::string removableTool =
        R"({ name: "RemovableTool", description: "Removable tool.", parameters: { type: "object" }, replay: { class: "pure" }, requires: [], readOnly: true, execute: function () { return { output: "removable" }; } })";
    const std::string addedTool =
        R"({ name: "AddedTool", description: "Added tool.", parameters: { type: "object" }, replay: { class: "pure" }, requires: [], readOnly: true, execute: function () { return { output: "added" }; } })";
    const std::string sourceV1 =
        "var __thinkingExtension = { default: { name: \"deltatools\", version: \"1.0.0\", tools: "
        "[" +
        gateTool + "," + removableTool + "] } };";
    const std::string sourceV2 =
        "var __thinkingExtension = { default: { name: \"deltatools\", version: \"1.0.0\", tools: "
        "[" +
        gateTool + "," + addedTool + "] } };";
    const std::string ext1 = writeDeltaExtension(base / "ext1", "deltatools-v1.js", sourceV1);
    const std::string ext2 = writeDeltaExtension(base / "ext2", "deltatools-v2.js", sourceV2);

    const std::string sessionId = createIdleSession(root, work);
    if (sessionId.empty()) return;
    {
        SessionStore store(root);
        auto session = store.openWritable(sessionId);
        if (!session) return;
        Json meta = session->state().docs.at("meta").value;
        meta.asObject().insert_or_assign("approvalMode", Json("ask"));
        auto committed =
            session->commit({Op{DocOp{"meta", 1, std::move(meta)}},
                             Op{DocOp{"x.generation.llm", 1,
                                      objectOf({{"url", Json(server.url("/v1/delta"))},
                                                {"wire", Json("anthropic-messages")}})}}});
        check(committed.has_value(), "prompt.delta_setup_docs");
    }
    auto host = makeHost(root, ext1);
    if (!host) return;
    check(host->submit(CommandEnvelope{2, "openView", objectOf({{"session", Json(sessionId)}})})
              .has_value(),
          "prompt.delta_open_view");
    auto input = host->submit(CommandEnvelope{
        3, "sendInput",
        objectOf(
            {{"session", Json(sessionId)}, {"text", Json("delta")}, {"mode", Json("prompt")}})});
    check(input.has_value(), "prompt.delta_send");
    std::string key;
    check(pollGate(*host, key, thinking::test::scaledTimeout(5000)), "prompt.delta_gate_pending");
    auto applied = host->submit(CommandEnvelope{
        4, "applyRegistry",
        objectOf({{"extensionsDir", Json(ext2)}, {"builtinsBundlePath", Json(manifestPath())}})});
    check(applied.has_value() && applied->find("registryHash") != nullptr,
          "prompt.delta_apply_registry_v2");
    auto approved = host->submit(CommandEnvelope{
        5, "approval",
        objectOf({{"session", Json(sessionId)}, {"key", Json(key)}, {"decision", Json("allow")}})});
    check(approved.has_value(), "prompt.delta_approve");
    check(pollLiveIdle(*host, thinking::test::scaledTimeout(8000)), "prompt.delta_finishes_idle");
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        std::vector<const thinking::kernel::RecipeRecord *> recipes;
        for (const auto &[id, recipe] : state.recipes) {
            (void)id;
            recipes.push_back(&recipe);
        }
        std::ranges::sort(recipes, [](const auto *a, const auto *b) { return a->seq < b->seq; });
        check(recipes.size() == 2, "prompt.delta_two_recipes");
        if (recipes.size() == 2) {
            check(canonical(recipes[0]->tools) == canonical(recipes[1]->tools),
                  "prompt.delta_tools_array_unchanged");
            check(recipes[1]->toolDeltas.isArray() && recipes[1]->toolDeltas.asArray().size() == 2,
                  "prompt.delta_two_delta_blocks");
            bool sawRemoval = false;
            bool sawAddition = false;
            for (const auto &block : recipes[1]->toolDeltas.asArray()) {
                if (block.find("type") != nullptr &&
                    block.find("type")->asString() == "tool_removal" &&
                    block.find("names") != nullptr && block.find("names")->isArray() &&
                    block.find("names")->asArray()[0].asString() == "RemovableTool") {
                    sawRemoval = true;
                }
                if (block.find("type") != nullptr &&
                    block.find("type")->asString() == "tool_addition") {
                    sawAddition = true;
                }
            }
            check(sawRemoval && sawAddition, "prompt.delta_removal_and_addition");
        }
        const Json promptDoc = docOf(state, "prompt");
        const auto &docTools = promptDoc.find("tools")->asArray();
        bool hasRemovable = false;
        bool hasAdded = false;
        for (const auto &tool : docTools) {
            if (tool.find("name")->asString() == "RemovableTool") hasRemovable = true;
            if (tool.find("name")->asString() == "AddedTool") hasAdded = true;
        }
        check(hasRemovable && !hasAdded, "prompt.delta_prompt_tools_initial_snapshot");
    }
    const auto bodies = server.bodies("/v1/delta");
    check(bodies.size() == 2, "prompt.delta_two_main_bodies");
    if (bodies.size() == 2) {
        const std::string &first = bodies[0];
        const std::string &second = bodies[1];
        check(first.contains("RemovableTool") && !first.contains("AddedTool"),
              "prompt.delta_first_request_initial_tools");
        check(second.contains("\"tool_removal\"") && second.contains("RemovableTool") &&
                  second.contains("\"tool_addition\"") && second.contains("AddedTool"),
              "prompt.delta_second_request_has_delta_blocks_tail");
        const std::size_t deltaPos = second.find("\"tool_removal\"");
        const std::size_t gatePos = second.find("call_gate_1");
        check(deltaPos != std::string::npos && gatePos != std::string::npos && deltaPos > gatePos,
              "prompt.delta_blocks_appended_after_messages");
    }
    check(host->shutdown().has_value(), "prompt.delta_shutdown");
    std::filesystem::remove_all(base);
}

static void testCompactionReinjectionOnce(MockSseServer &server) {
    const auto base = std::filesystem::temp_directory_path() / "thinking-prompt-reinject";
    std::filesystem::remove_all(base);
    const std::string baseStr = std::filesystem::weakly_canonical(base).string();
    const std::string work = baseStr + "/work";
    const std::string root = baseStr + "/sessions";
    std::filesystem::create_directories(work);
    writeFile(work + "/AGENTS.md", "REINJECT RULE");
    const std::string sessionId = createIdleSession(root, work);
    if (sessionId.empty()) return;
    {
        SessionStore store(root);
        auto session = store.openWritable(sessionId);
        if (!session) return;
        const std::uint64_t seq = session->state().seq + 1;
        EntryOp fixture;
        fixture.kind = "user";
        fixture.body = objectOf(
            {{"message",
              objectOf({{"role", Json("user")}, {"content", Json(std::string(2000, 'x'))}})}});
        TaskOp task;
        task.type = "create";
        task.id = taskId(seq, 0);
        task.name = "generation";
        task.version = "0.1.0";
        task.phase = "prepare";
        Json inbox = arrayOf({objectOf({{"id", Json("inbox-1")},
                                        {"kind", Json("prompt")},
                                        {"content", Json("compact prompt")},
                                        {"seq", Json(static_cast<std::int64_t>(seq))},
                                        {"state", Json("queued")}}),
                              objectOf({{"id", Json("inbox-2")},
                                        {"kind", Json("follow_up")},
                                        {"content", Json("after compact")},
                                        {"seq", Json(static_cast<std::int64_t>(seq))},
                                        {"state", Json("queued")}})});
        auto committed = session->commit(
            {Op{DocOp{"x.generation.llm", 1,
                      objectOf({{"url", Json(server.url("/v1/promptcompact"))},
                                {"wire", Json("anthropic-messages")}})}},
             Op{DocOp{"x.compaction", 1, objectOf({{"autoCompactThreshold", Json(100)}})}},
             Op{DocOp{"inbox", 1, std::move(inbox)}}, Op{fixture}, Op{task}});
        check(committed.has_value(), "prompt.reinject_fixture_commit");
    }
    auto host = makeHost(root);
    if (!host) return;
    bool done = false;
    const auto deadline = std::chrono::steady_clock::now() + thinking::test::scaledTimeout(8000);
    while (std::chrono::steady_clock::now() < deadline) {
        SessionStore peek(root);
        auto ro = peek.openReadOnly(sessionId);
        if (ro) {
            const auto it = ro->state().tasks.find("t-3-0");
            if (it != ro->state().tasks.end() && it->second.status == "done") {
                done = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(done, "prompt.reinject_run_done");
    check(server.summaryHits("/v1/promptcompact") == 1, "prompt.reinject_one_summary");
    const auto bodies = server.bodies("/v1/promptcompact");
    std::vector<std::string> mainBodies;
    for (const auto &body : bodies) {
        if (!body.contains("You compress conversations into structured summaries")) {
            mainBodies.push_back(body);
        }
    }
    check(mainBodies.size() == 2, "prompt.reinject_two_main_requests");
    if (mainBodies.size() == 2) {
        check(mainBodies[0].contains("<harness type=\\\"project_instructions\\\">") &&
                  mainBodies[0].contains("REINJECT RULE") &&
                  mainBodies[0].contains("The conversation was just compacted"),
              "prompt.reinject_first_main_contains_project_instructions");
        check(!mainBodies[1].contains("harness type=\\\"project_instructions\\\""),
              "prompt.reinject_second_main_no_reinjection");
    }
    SessionStore store(root);
    auto ro = store.openReadOnly(sessionId);
    if (ro) {
        const auto &state = ro->state();
        bool hasCompaction = false;
        for (const auto &id : state.entryOrder) {
            const auto entryIt = state.entries.find(id);
            if (entryIt != state.entries.end() && entryIt->second.kind == "compaction") {
                hasCompaction = true;
            }
        }
        check(hasCompaction, "prompt.reinject_compaction_present");
        bool allDone = true;
        for (const auto &[id, task] : state.tasks) {
            (void)id;
            if (task.status != "done") allDone = false;
        }
        check(allDone, "prompt.reinject_all_tasks_done");
    }
    check(host->shutdown().has_value(), "prompt.reinject_shutdown");
    std::filesystem::remove_all(base);
}

int main() {
    MockSseServer server;
    testPromptAssemblyAndDeterminism(server);
    testTruncationAndEmptySections(server);
    testToolDelta(server);
    testCompactionReinjectionOnce(server);
    return g_fail == 0 ? 0 : 1;
}
