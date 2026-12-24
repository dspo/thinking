#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <rtxui/rtxui.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "demo/app.h"
#include "demo/backend.h"
#include "demo/instance_lock.h"
#include "kernel/commit/ops.h"
#include "kernel/common/hash.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/signal/sha256.h"
#include "thinking/host.h"

namespace {

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::DocOp;
using thinking::kernel::EntryOp;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::SessionStore;

int g_fail = 0;

void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

bool hasText(const std::string &screen, std::string_view needle) { return screen.contains(needle); }

std::string readText(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool writeText(const std::filesystem::path &path, const std::string &content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto written = thinking::kernel::writeAtomicFile(path.string(), content);
    return written.has_value();
}

std::string writeEmptyManifest(const std::filesystem::path &dir) {
    const auto path = dir / "empty-manifest.json";
    check(writeText(path, "[]"), "tui_host.empty_manifest");
    return path.string();
}

std::string writeExtensionManifest(const std::filesystem::path &base, const std::string &name,
                                   const std::string &bundle) {
    const auto dist = base / (name + "-dist");
    const auto file = dist / (name + "-0.1.0.js");
    check(writeText(file, bundle), "tui_host.extension_bundle");
    const Json manifest = Json(
        thinking::kernel::arrayOf({objectOf({{"name", Json(name)},
                                             {"version", Json("0.1.0")},
                                             {"sha256", Json(thinking::kernel::sha256Hex(bundle))},
                                             {"file", Json((name + "-0.1.0.js"))}})}));
    const auto manifestPath = dist / "manifest.json";
    check(writeText(manifestPath, thinking::kernel::canonical(manifest)),
          "tui_host.extension_manifest");
    return manifestPath.string();
}

std::string builtinsManifestPath() {
    return (std::filesystem::path(__FILE__).parent_path().parent_path() / "extensions" / "dist" /
            "manifest.json")
        .string();
}

bool pumpUntil(rtxui::TimelineScreen &screen, const std::function<bool()> &condition,
               int maxSteps = 600) {
    for (int step = 0; step < maxSteps; ++step) {
        screen.Advance(40);
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    screen.Advance(0);
    return condition();
}

bool hasAssistantBody(const thinking::tui::TuiApp &app, const std::string &body) {
    return std::ranges::any_of(app.chat_rows, [&body](const auto &row) {
        return row.kind == "assistant" && row.body == body;
    });
}

void sendEscape(rtxui::TimelineScreen &screen) {
    screen.Input("\x1b");
    screen.Advance(120);
}

// ---- 单实例锁 & 真实 Host 启动冲突 ----

void testInstanceLockAndBackendConflict() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-tui-host-lock";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string manifest = writeEmptyManifest(base);

    auto lock = thinking::tui::InstanceLock::acquire(root);
    check(lock.has_value(), "tui_host.lock.acquire");
    if (!lock) return;
    const std::string payload = readText(std::filesystem::path(root) / ".thinking-tui.lock");
    check(payload.contains("\"pid\":") && payload.contains(std::to_string(::getpid())),
          "tui_host.lock.pid_payload");
    auto busy = thinking::tui::InstanceLock::acquire(root);
    check(!busy.has_value() && busy.error().contains("another Thinking TUI"), "tui_host.lock.busy");
    {
        auto owned = std::make_unique<thinking::tui::InstanceLock>(std::move(*lock));
        owned.reset();
    }
    {
        auto reacquired = thinking::tui::InstanceLock::acquire(root);
        check(reacquired.has_value(), "tui_host.lock.release_reacquire");
    }

    thinking::tui::TuiLaunchOptions options;
    options.sessions_root = root;
    options.cwd = (base / "work").string();
    options.builtins_bundle_path = manifest;

    thinking::tui::TuiBackend first;
    std::string error;
    check(first.start(options, &error), "tui_host.backend.start_first");
    thinking::tui::TuiBackend second;
    check(!second.start(options, &error) && error.contains("another Thinking TUI"),
          "tui_host.backend.second_instance_rejected");
    first.shutdown();
    check(second.start(options, &error), "tui_host.backend.start_after_release");
    second.shutdown();
}

// ---- 真实 Host 会话的 slash 管理命令与文档/视图事件 ----

void testRealSlashCommandsAndState() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-tui-host-slash";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string work = (base / "work").string();
    std::filesystem::create_directories(work);
    const std::string manifest = writeEmptyManifest(base);

    auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
    thinking::tui::TuiLaunchOptions options;
    options.sessions_root = root;
    options.cwd = work;
    options.model = "opencode-go/glm-5.2";
    options.provider = "opencode-go";
    options.builtins_bundle_path = manifest;
    std::string error;
    check(app->start(options, &error), "tui_host.slash.start");
    rtxui::TimelineScreen screen(app, 108, 34);
    screen.Advance(0);
    check(app->session_title == "New session", "tui_host.slash.initial_session_title");
    check(app->modelStatusText() == "opencode-go/glm-5.2", "tui_host.slash.model_status");
    check(hasText(screen.Text(), "What should we build?"), "tui_host.slash.empty_state");
    check(hasText(screen.Text(), "Thinking · runtime session"), "tui_host.slash.real_footer");
    check(!hasText(screen.Text(), "RTXUI prototype · mock data"), "tui_host.slash.no_mock_footer");
    check(app->loadEarlierClass() == "load-earlier hidden", "tui_host.slash.no_earlier");
    // 空 manifest 下启动目录请求失败会给出一次普通错误 toast；先消费掉，避免干扰后续断言。
    pumpUntil(screen, [&] { return app->toast_message.contains("catalog"); }, 120);

    screen.Input("/rename Renamed Session\r");
    screen.Advance(0);
    check(pumpUntil(screen, [&] { return app->session_title == "Renamed Session"; }),
          "tui_host.slash.rename_view_commit");
    check(hasText(screen.Text(), "Renamed Session"), "tui_host.slash.rename_rendered");

    screen.Input("/effort high\r");
    screen.Advance(0);
    check(pumpUntil(screen, [&] { return app->session_effort == "high"; }),
          "tui_host.slash.effort_agent_doc");
    check(hasText(screen.Text(), "high"), "tui_host.slash.effort_rendered");

    screen.Input("/access nope\r");
    screen.Advance(0);
    check(app->toast_message.contains("/access"), "tui_host.slash.access_invalid_hint");
    screen.Input("/export csv\r");
    screen.Advance(0);
    check(app->toast_message.contains("/export"), "tui_host.slash.export_invalid_hint");

    screen.Input("/export md\r");
    screen.Advance(0);
    std::filesystem::path exportedFile;
    std::string exportedContent;
    const bool exported = pumpUntil(screen, [&] {
        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator(work, ec)) {
            const std::string name = entry.path().filename().string();
            if (!name.starts_with("thinking-export-") || !name.ends_with(".md")) continue;
            exportedFile = entry.path();
            exportedContent = readText(entry.path());
            return exportedContent.contains("# Renamed Session");
        }
        return false;
    });
    check(exported && exportedContent.contains("# Renamed Session"),
          "tui_host.slash.export_writes_markdown");
    std::error_code cleanupEc;
    if (!exportedFile.empty()) std::filesystem::remove(exportedFile, cleanupEc);

    auto sessionCount = [&] {
        SessionStore store(root);
        auto ids = store.listSessions();
        return ids ? ids->size() : std::size_t{0};
    };
    check(sessionCount() == 1, "tui_host.slash.one_session_before_fork");
    screen.Input("/fork\r");
    screen.Advance(0);
    check(pumpUntil(screen, [&] { return sessionCount() == 2; }),
          "tui_host.slash.fork_creates_session");
    check(pumpUntil(screen, [&] { return app->session_title == "Renamed Session"; }),
          "tui_host.slash.fork_opened_view");

    screen.Input("/new\r");
    screen.Advance(0);
    check(pumpUntil(screen, [&] { return sessionCount() == 3; }),
          "tui_host.slash.new_creates_session");
    check(pumpUntil(screen, [&] { return app->session_title == "New session"; }),
          "tui_host.slash.new_opened_view");
    {
        SessionStore store(root);
        auto ids = store.listSessions();
        bool inherited = false;
        if (ids && !ids->empty()) {
            const std::string newest = ids->back();
            auto ro = store.openReadOnly(newest);
            if (ro) {
                const auto it = ro->state().docs.find("agent");
                if (it != ro->state().docs.end() && it->second.value.isObject()) {
                    const Json *model = it->second.value.find("model");
                    const Json *provider = it->second.value.find("provider");
                    inherited = model != nullptr && model->isString() &&
                                model->asString() == "opencode-go/glm-5.2" && provider != nullptr &&
                                provider->isString() && provider->asString() == "opencode-go";
                }
            }
        }
        check(inherited, "tui_host.slash.new_inherits_model");
    }

    screen.Input("/sessions\r");
    screen.Advance(0);
    check(app->show_sessions && app->session_rows.size() == 3, "tui_host.slash.sessions_list_real");
    screen.Input("Renamed");
    screen.Advance(0);
    check(app->session_rows.size() == 2, "tui_host.slash.sessions_filter_real");
    screen.Input("\r");
    screen.Advance(0);
    check(!app->show_sessions, "tui_host.slash.sessions_closed");
    check(pumpUntil(screen, [&] { return app->session_title == "Renamed Session"; }),
          "tui_host.slash.session_open_updates_view");
    check(hasText(screen.Text(), "Renamed Session"), "tui_host.slash.session_open_rendered");

    screen.Input("/inspect\r");
    screen.Advance(0);
    check(app->show_inspect && hasText(screen.Text(), "检查面板"), "tui_host.slash.inspect_real");
    screen.Input("2");
    screen.Advance(0);
    check(app->inspect_tab == 1, "tui_host.slash.inspect_tab");
    sendEscape(screen);
    check(!app->show_inspect, "tui_host.slash.inspect_closed");

    screen.Input("/model\r");
    screen.Advance(0);
    check(app->show_model_picker && hasText(screen.Text(), "选择模型"),
          "tui_host.slash.model_picker_real");
    sendEscape(screen);
    check(!app->show_model_picker, "tui_host.slash.model_picker_closed");

    bool quit = false;
    app->on_quit = [&quit] { quit = true; };
    screen.Input("\x03");
    check(quit, "tui_host.slash.ctrl_c_quit");
    app->shutdown();
}

// ---- 真实视图条目渲染（user/assistant/thinking/tool/uncertain）----

void testRealTranscriptRendering() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-tui-host-render";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string work = (base / "work").string();
    std::filesystem::create_directories(work);
    const std::string manifest = writeEmptyManifest(base);
    const std::string sessionId = "0190f0e0-0000-7000-8000-0000000000ab";
    {
        SessionStore store(root);
        check(store.createSession(sessionId, 1700000000000LL).has_value(),
              "tui_host.render.create_session");
        auto session = store.openWritable(sessionId);
        check(session.has_value(), "tui_host.render.open_writable");
        if (session) {
            const Json meta =
                objectOf({{"sessionId", Json(sessionId)},
                          {"title", Json("Rendered Session")},
                          {"cwd", Json(work)},
                          {"writableRoots", Json(thinking::kernel::arrayOf({Json(work)}))},
                          {"accessMode", Json("full")},
                          {"approvalMode", Json("auto")},
                          {"createdAt", Json(1700000000000LL)}});
            const Json agent = objectOf({{"provider", Json("opencode-go")},
                                         {"model", Json("opencode-go/glm-5.2")},
                                         {"effort", Json("high")},
                                         {"extensions", Json::array()}});
            EntryOp user;
            user.kind = "user";
            user.body = objectOf({{"message", objectOf({{"role", Json("user")},
                                                        {"content", Json("question body")}})}});
            EntryOp assistant;
            assistant.kind = "assistant";
            const Json thinkingBlock =
                objectOf({{"type", Json("thinking")}, {"thinking", Json("deep thought")}});
            const Json textBlock = objectOf({{"type", Json("text")}, {"text", Json("reply body")}});
            const Json toolBlock = objectOf({{"type", Json("tool_use")},
                                             {"id", Json("call_1")},
                                             {"name", Json("Read")},
                                             {"input", objectOf({{"path", Json("src/a.ts")}})}});
            assistant.body =
                objectOf({{"message",
                           objectOf({{"role", Json("assistant")},
                                     {"content", Json(thinking::kernel::arrayOf(
                                                     {thinkingBlock, textBlock, toolBlock}))}})}});
            EntryOp result;
            result.kind = "tool_result";
            result.body = objectOf({{"toolUseId", Json("call_1")},
                                    {"name", Json("Read")},
                                    {"content", Json("file-data")},
                                    {"isError", Json(false)}});
            EntryOp uncertain;
            uncertain.kind = "tool_result";
            uncertain.body = objectOf(
                {{"toolUseId", Json("call_2")},
                 {"name", Json("Bash")},
                 {"content", Json("maybe-done")},
                 {"isError", Json(false)},
                 {"details", objectOf({{"uncertain", Json(true)}, {"key", Json("eff-1")}})}});
            const auto committed =
                session->commit({Op{DocOp{"meta", 1, meta}}, Op{DocOp{"agent", 1, agent}}, Op{user},
                                 Op{assistant}, Op{result}, Op{uncertain}});
            check(committed.has_value(), "tui_host.render.fixture_commit");
        }
    }

    auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
    thinking::tui::TuiLaunchOptions options;
    options.sessions_root = root;
    options.cwd = work;
    options.builtins_bundle_path = manifest;
    std::string error;
    check(app->start(options, &error), "tui_host.render.start");
    rtxui::TimelineScreen screen(app, 108, 34);
    screen.Advance(0);
    check(app->session_title == "Rendered Session", "tui_host.render.session_title");
    check(app->session_effort == "high", "tui_host.render.effort");
    check(app->modelStatusText() == "opencode-go/glm-5.2", "tui_host.render.model_status");
    check(!app->emptyConversation(), "tui_host.render.not_empty");
    check(app->chat_rows.size() >= 5, "tui_host.render.row_count");

    bool sawUser = false;
    bool sawAssistant = false;
    bool sawThinking = false;
    bool sawTool = false;
    bool sawUncertain = false;
    for (const auto &row : app->chat_rows) {
        if (row.kind == "user" && row.body == "question body") {
            sawUser = true;
            check(!row.show_who && row.who.empty(), "tui_host.render.user_no_label");
        }
        if (row.kind == "assistant" && row.body == "reply body") {
            sawAssistant = true;
            check(!row.show_who && row.who.empty(), "tui_host.render.assistant_no_label");
        }
        if (row.kind == "thinking" && row.detail == "deep thought") {
            sawThinking = true;
            check(row.show_who && row.who == "thinking" && row.expandable && !row.expanded,
                  "tui_host.render.thinking_collapsed");
        }
        if (row.kind == "tool" && row.who == "Read") {
            sawTool = true;
            check(row.badge == "✓" && row.meta == "src/a.ts" && row.detail == "file-data" &&
                      row.expandable && row.show_who,
                  "tui_host.render.tool_result_merged");
        }
        if (row.kind == "uncertain" && row.who == "effect_uncertain") {
            sawUncertain = true;
            check(row.badge == "⚠" && row.meta == "eff-1" && row.body == "maybe-done",
                  "tui_host.render.uncertain_row");
        }
    }
    check(sawUser && sawAssistant && sawThinking && sawTool && sawUncertain,
          "tui_host.render.all_row_kinds");
    const std::string screenText = screen.Text();
    check(hasText(screenText, "question body") && hasText(screenText, "reply body"),
          "tui_host.render.bodies_rendered");
    check(!hasText(screenText, "deep thought"), "tui_host.render.thinking_body_hidden");
    const int thinkingLine = [&] {
        std::size_t start = 0;
        int line = 0;
        while (start <= screenText.size()) {
            const std::size_t end = screenText.find('\n', start);
            const std::string_view row(
                screenText.data() + start,
                (end == std::string::npos ? screenText.size() : end) - start);
            if (row.contains("thinking") && row.contains("▸")) return line;
            if (end == std::string::npos) break;
            start = end + 1;
            ++line;
        }
        return -1;
    }();
    check(thinkingLine >= 0, "tui_host.render.thinking_line_visible");
    if (thinkingLine >= 0) {
        screen.Click(8, thinkingLine);
        screen.Advance(0);
        check(hasText(screen.Text(), "deep thought"), "tui_host.render.thinking_expand_click");
    }
    app->shutdown();
}

// ---- 真实 loadEarlier：视图窗口只取最近 100 条，点击/PageUp 回补更早条目 ----

void testRealLoadEarlier() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-tui-host-earlier";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string work = (base / "work").string();
    std::filesystem::create_directories(work);
    const std::string manifest = writeEmptyManifest(base);
    const std::string sessionId = "0190f0e0-0000-7000-8000-0000000000ef";
    {
        SessionStore store(root);
        check(store.createSession(sessionId, 1700000000000LL).has_value(),
              "tui_host.earlier.create_session");
        auto session = store.openWritable(sessionId);
        if (!session) return;
        const Json meta =
            objectOf({{"sessionId", Json(sessionId)},
                      {"title", Json("Many Entries")},
                      {"cwd", Json(work)},
                      {"writableRoots", Json(thinking::kernel::arrayOf({Json(work)}))},
                      {"accessMode", Json("full")},
                      {"approvalMode", Json("auto")},
                      {"createdAt", Json(1700000000000LL)}});
        const Json agent = objectOf({{"provider", Json("opencode-go")},
                                     {"model", Json("opencode-go/glm-5.2")},
                                     {"effort", Json("medium")},
                                     {"extensions", Json::array()}});
        std::vector<Op> ops;
        ops.emplace_back(DocOp{"meta", 1, meta});
        ops.emplace_back(DocOp{"agent", 1, agent});
        for (int i = 0; i < 120; ++i) {
            EntryOp entry;
            entry.kind = "user";
            entry.body = objectOf(
                {{"message", objectOf({{"role", Json("user")},
                                       {"content", Json("entry-" + std::to_string(i))}})}});
            ops.emplace_back(entry);
        }
        check(session->commit(std::move(ops)).has_value(), "tui_host.earlier.fixture_commit");
    }
    auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
    thinking::tui::TuiLaunchOptions options;
    options.sessions_root = root;
    options.cwd = work;
    options.builtins_bundle_path = manifest;
    std::string error;
    check(app->start(options, &error), "tui_host.earlier.start");
    rtxui::TimelineScreen screen(app, 108, 34);
    screen.Advance(0);
    check(app->chat_rows.size() == 100, "tui_host.earlier.window_100");
    check(app->loadEarlierClass() == "load-earlier", "tui_host.earlier.indicator_visible");
    app->LoadEarlier();
    screen.Advance(0);
    check(app->chat_rows.size() == 120, "tui_host.earlier.all_entries_loaded");
    check(app->loadEarlierClass() == "load-earlier hidden",
          "tui_host.earlier.indicator_hidden_after_load");
    check(app->chat_rows.front().body == "entry-0", "tui_host.earlier.oldest_first");
    check(std::ranges::any_of(app->chat_rows,
                              [](const auto &row) { return row.body == "entry-119"; }),
          "tui_host.earlier.newest_present");
    app->shutdown();
}

// ---- 多会话：默认恢复最近活跃；--session 指定；--new 强制新建；/new 继承模型 ----

void testStartupSessionSelection() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-tui-host-sessions";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string work = (base / "work").string();
    std::filesystem::create_directories(work);
    const std::string manifest = writeEmptyManifest(base);
    std::int64_t now = 1000;
    HostOptions hostOptions;
    hostOptions.sessionsRoot = root;
    hostOptions.builtinsBundlePath = manifest;
    hostOptions.clock = [&now] { return now; };
    auto host = Host::create(hostOptions);
    check(host.has_value(), "tui_host.sessions.host_create");
    if (!host) return;
    std::uint32_t commandId = 1;
    auto submit = [&](const std::string &cmd, Json args) {
        return (*host)->submit(CommandEnvelope{commandId++, cmd, std::move(args)});
    };
    now = 1000;
    auto createdA =
        submit("createSession", objectOf({{"cwd", Json(work)}, {"title", Json("Session A")}}));
    check(createdA.has_value(), "tui_host.sessions.create_a");
    const std::string idA = createdA ? createdA->find("sessionId")->asString() : "";
    now = 2000;
    auto createdB =
        submit("createSession", objectOf({{"cwd", Json(work)}, {"title", Json("Session B")}}));
    check(createdB.has_value(), "tui_host.sessions.create_b");
    const std::string idB = createdB ? createdB->find("sessionId")->asString() : "";
    // A 创建更早但最后活跃更晚：默认应恢复 A（按 last commit ts，不是 createdAt）。
    // commit 行时间戳使用系统墙钟，留出毫秒间隔避免同毫秒并列。
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    now = 4000;
    auto renamedA =
        submit("rename", objectOf({{"session", Json(idA)}, {"title", Json("Session A Active")}}));
    check(renamedA.has_value(), "tui_host.sessions.rename_a");
    const auto shutdown = (*host)->shutdown();
    check(shutdown.has_value(), "tui_host.sessions.shutdown");
    (*host).reset();

    thinking::tui::TuiLaunchOptions options;
    options.sessions_root = root;
    options.cwd = work;
    options.builtins_bundle_path = manifest;
    {
        auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
        std::string error;
        check(app->start(options, &error) && app->session_title == "Session A Active",
              "tui_host.sessions.default_latest_active");
        app->shutdown();
    }
    {
        auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
        options.session_id = idB;
        std::string error;
        check(app->start(options, &error) && app->session_title == "Session B",
              "tui_host.sessions.explicit_session_id");
        app->shutdown();
        options.session_id.clear();
    }
    {
        auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
        options.new_session = true;
        options.model = "opencode-go/glm-5.2";
        options.provider = "opencode-go";
        std::string error;
        check(app->start(options, &error) && app->session_title == "New session",
              "tui_host.sessions.force_new");
        app->shutdown();
        options.new_session = false;
    }
    {
        SessionStore store(root);
        auto ids = store.listSessions();
        check(ids && ids->size() == 3, "tui_host.sessions.three_sessions");
        if (ids && ids->size() == 3) {
            const std::string newest = ids->back();
            auto ro = store.openReadOnly(newest);
            bool agentOk = false;
            if (ro) {
                const auto it = ro->state().docs.find("agent");
                if (it != ro->state().docs.end() && it->second.value.isObject()) {
                    const Json *model = it->second.value.find("model");
                    const Json *provider = it->second.value.find("provider");
                    agentOk = model != nullptr && model->isString() &&
                              model->asString() == "opencode-go/glm-5.2" && provider != nullptr &&
                              provider->isString() && provider->asString() == "opencode-go";
                }
            }
            check(agentOk, "tui_host.sessions.new_session_model");
        }
    }
}

// ---- 真实登录事件：code 在阻塞设备流完成前即时到达、取消与关闭不挂起 ----

const char *kMockLoginBundle = R"JS(
var __thinkingExtension = { default: {
  name: "mocklogin",
  version: "0.1.0",
  descriptions: { summary: "Mock login commands." },
  commands: [
    { name: "login", run: async function (ctx) {
        ctx.emit("login", { state: "form", providers: [
          { id: "fast", label: "Fast Provider", authed: false },
          { id: "slow", label: "Slow Provider", authed: false }
        ]});
        return { result: { ok: true } };
      } },
    { name: "login_select", run: async function (ctx, args) {
        var provider = args && args.provider ? String(args.provider) : "";
        ctx.emit("login", { state: "code", provider: provider, userCode: "CODE-777",
                            verificationUri: "https://opencode.ai/device", expiresAt: 999999 });
        await ctx.sleep(provider === "slow" ? 5000 : 120);
        ctx.emit("login", { state: "success", provider: provider,
                            email: "dev@example.com", orgName: "Personal" });
        return { result: { ok: true, provider: provider } };
      } },
    { name: "login_api_key", run: async function (ctx, args) {
        ctx.emit("login", { state: "success", provider: String((args && args.provider) || ""),
                            email: "key@example.com" });
        return { result: { ok: true } };
      } },
    { name: "login_cancel", run: async function () { return { result: { ok: true } }; } },
    { name: "catalog", run: async function (ctx) {
        ctx.emit("models", { source: "thinking", ok: true, items: [
          { provider: "mock", id: "mock-1", name: "Mock One", contextWindow: 128000,
            reasoning: true, hasKey: true, current: false }
        ]});
        return { result: { ok: true } };
      } }
  ]
} };
)JS";

void testRealLoginEventsAndCancel() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-tui-host-login";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string work = (base / "work").string();
    std::filesystem::create_directories(work);
    const std::string manifest = writeExtensionManifest(base, "mocklogin", kMockLoginBundle);

    auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
    thinking::tui::TuiLaunchOptions options;
    options.sessions_root = root;
    options.cwd = work;
    options.builtins_bundle_path = manifest;
    std::string error;
    check(app->start(options, &error), "tui_host.login.start");
    rtxui::TimelineScreen screen(app, 108, 34);
    screen.Advance(0);
    pumpUntil(screen, [&] { return !app->modelCountLabel().contains("正在加载"); }, 60);

    screen.Input("/login\r");
    screen.Advance(0);
    check(pumpUntil(screen,
                    [&] {
                        return app->login_visible && app->login_kind == 1 &&
                               app->login_providers.size() == 2;
                    }),
          "tui_host.login.form_event");
    check(hasText(screen.Text(), "Fast Provider") && hasText(screen.Text(), "Slow Provider"),
          "tui_host.login.form_rendered");

    screen.Input("\x1b");
    screen.Advance(120);
    check(!app->login_visible, "tui_host.login.form_escape_closes");

    app->OpenLogin();
    check(pumpUntil(
              screen,
              [&] {
                  return app->login_visible && app->login_kind == 1 &&
                         app->login_providers.size() == 2;
              },
              80),
          "tui_host.login.form_reopened");
    app->LoginPickProvider(0);
    app->LoginStartSelected();
    const bool sawCode = pumpUntil(
        screen,
        [&] {
            return app->login_visible && app->login_kind == 2 && app->login_user_code == "CODE-777";
        },
        80);
    check(sawCode, "tui_host.login.code_event_immediate");
    if (sawCode) {
        check(hasText(screen.Text(), "CODE-777"), "tui_host.login.code_rendered");
    }
    check(pumpUntil(
              screen, [&] { return app->login_kind == 3; }, 120),
          "tui_host.login.success_event");
    check(app->login_account.contains("dev@example.com"), "tui_host.login.success_account");
    // 提交后旧事件不应再次把卡片翻回 code。
    for (int i = 0; i < 20; ++i) {
        screen.Advance(40);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    check(app->login_kind == 3, "tui_host.login.no_duplicate_code_flip");
    app->CloseLogin();
    check(!app->login_visible, "tui_host.login.success_close");

    // 真实目录事件填充模型选择，setModel 落盘到 agent doc。
    check(pumpUntil(
              screen,
              [&] {
                  return app->model_items.size() == 1 &&
                         app->model_items[0].route_key == "mock/mock-1";
              },
              80),
          "tui_host.login.models_event_items");
    app->OpenModels();
    check(pumpUntil(
              screen, [&] { return app->model_rows.size() == 1; }, 40),
          "tui_host.login.model_picker_rows");
    app->PickModel(0);
    check(pumpUntil(
              screen,
              [&] {
                  SessionStore store(root);
                  auto ids = store.listSessions();
                  if (!ids || ids->empty()) return false;
                  auto ro = store.openReadOnly(ids->front());
                  if (!ro) return false;
                  const auto it = ro->state().docs.find("agent");
                  if (it == ro->state().docs.end() || !it->second.value.isObject()) {
                      return false;
                  }
                  const Json *model = it->second.value.find("model");
                  const Json *provider = it->second.value.find("provider");
                  return model != nullptr && model->isString() &&
                         model->asString() == "mock/mock-1" && provider != nullptr &&
                         provider->isString() && provider->asString() == "mock";
              },
              80),
          "tui_host.login.set_model_persisted");
    check(app->modelStatusText() == "mock/mock-1", "tui_host.login.set_model_status");
    check(app->context_label.contains("128k"), "tui_host.login.context_window_from_catalog");
    app->CloseModels();
    check(!app->show_model_picker, "tui_host.login.model_picker_closed");

    // API Key 登录：提交后立即清空输入，success 事件驱动卡片。
    screen.Input("/login\r");
    screen.Advance(0);
    check(pumpUntil(
              screen, [&] { return app->login_visible && app->login_kind == 1; }, 80),
          "tui_host.login.apikey_form");
    app->LoginToggleApiKey();
    app->login_api_key = "sk-test-secret";
    app->LoginSubmitApiKey();
    check(app->login_api_key.empty() && !app->login_api_key_open,
          "tui_host.login.apikey_cleared_immediately");
    check(
        pumpUntil(
            screen,
            [&] { return app->login_kind == 3 && app->login_account.contains("key@example.com"); },
            80),
        "tui_host.login.apikey_success_event");
    app->CloseLogin();
    check(!app->login_visible, "tui_host.login.apikey_closed");

    app->OpenLogin();
    pumpUntil(
        screen,
        [&] {
            return app->login_visible && app->login_kind == 1 && app->login_providers.size() == 2;
        },
        80);
    app->LoginPickProvider(1);  // slow：5s sleep
    app->LoginStartSelected();
    const bool sawSlowCode = pumpUntil(
        screen,
        [&] {
            return app->login_visible && app->login_kind == 2 && app->login_user_code == "CODE-777";
        },
        80);
    check(sawSlowCode, "tui_host.login.slow_code_visible");
    app->LoginCancel();
    check(!app->login_visible && app->login_kind == 0, "tui_host.login.cancel_closes");
    const auto cancelStart = std::chrono::steady_clock::now();
    app->shutdown();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - cancelStart)
                             .count();
    check(elapsed < 1500, "tui_host.login.cancel_shutdown_not_blocked");
}

// ---- 真实流式文本 → 工具审批 → 允许 → 完成（builtins + mock SSE）----

std::string sseEvent(const std::string &event, const std::string &data) {
    return "event: " + event + "\ndata: " + data + "\n\n";
}

std::string escapeJson(const std::string &text) {
    std::string out;
    for (const char c : text) {
        if (c == '\\' || c == '"') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

std::string toolUseStream(const std::string &callId, const std::string &name,
                          const std::string &path) {
    const std::string partial = R"({"path":")" + path + R"("})";
    const std::string encoded = escapeJson(partial);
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
                   encoded + R"("}})") +
           sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
           sseEvent(
               "message_delta",
               R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":3}})") +
           sseEvent("message_stop", R"({"type":"message_stop"})");
}

std::string fastTextStream(const std::string &text) {
    return sseEvent(
               "message_start",
               R"({"type":"message_start","message":{"id":"msg_done","model":"mock-model","usage":{"input_tokens":8,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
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

class TinySseServer {
public:
    TinySseServer() : listenFd(::socket(AF_INET, SOCK_STREAM, 0)) {
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        const bool bound = ::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0;
        check(bound, "tui_host.sse.bind");
        ::listen(listenFd, 16);
        socklen_t len = sizeof(addr);
        ::getsockname(listenFd, reinterpret_cast<sockaddr *>(&addr), &len);
        port = ntohs(addr.sin_port);
        thread = std::thread([this] { acceptLoop(); });
    }

    ~TinySseServer() {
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
                handle(fd);
                ::close(fd);
            });
        }
    }

    void handle(int fd) {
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
        std::string lower = buffer.substr(0, headerEnd);
        for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::size_t contentLength = 0;
        const std::size_t cl = lower.find("content-length:");
        if (cl != std::string::npos) {
            try {
                contentLength = static_cast<std::size_t>(std::stoull(buffer.substr(cl + 15)));
            } catch (...) {
                contentLength = 0;
            }
        }
        while (buffer.size() < headerEnd + contentLength) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            buffer.append(chunk, static_cast<std::size_t>(n));
        }
        if (path != "/v1/messages") {
            sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        const int requestIndex = requests.fetch_add(1);
        sendAll(fd,
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n");
        if (requestIndex == 0) {
            sendAll(
                fd,
                sseEvent(
                    "message_start",
                    R"({"type":"message_start","message":{"id":"msg_live","model":"mock-model","usage":{"input_tokens":5,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}}})") +
                    sseEvent(
                        "content_block_start",
                        R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"));
            const std::vector<std::string> pieces = {"strea", "med ", "reply"};
            for (const auto &piece : pieces) {
                sendAll(
                    fd,
                    sseEvent(
                        "content_block_delta",
                        std::string(
                            R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":")") +
                            piece + R"("}})"));
                std::this_thread::sleep_for(std::chrono::milliseconds(70));
            }
            sendAll(
                fd,
                sseEvent("content_block_stop", R"({"type":"content_block_stop","index":0})") +
                    sseEvent(
                        "message_delta",
                        R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":2}})") +
                    sseEvent("message_stop", R"({"type":"message_stop"})"));
            return;
        }
        if (requestIndex == 1) {
            sendAll(fd, toolUseStream("call_write_1", "MockWrite", "/b"));
            return;
        }
        sendAll(fd, fastTextStream("write complete"));
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
    std::atomic<int> requests{0};
};

const char *kMockToolsBundle = R"JS(
var __thinkingExtension = { default: {
  name: "mocktools",
  version: "0.1.0",
  descriptions: { summary: "Mock tools." },
  tools: [
    { name: "MockWrite", description: "Mock write.", parameters: { type: "object" },
      replay: { class: "atMostOnce" }, requires: [], requiresApproval: true,
      execute: function (args) { return { output: "wrote:" + String((args && args.path) || "") }; } }
  ]
} };
)JS";

struct ScopedEnv {
    std::string key;
    std::optional<std::string> previous;
    ScopedEnv(const char *name, const char *value) : key(name) {
        if (const char *old = std::getenv(name); old != nullptr) previous = old;
        ::setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (previous)
            ::setenv(key.c_str(), previous->c_str(), 1);
        else
            ::unsetenv(key.c_str());
    }
};

void testRealStreamingAndApproval() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-tui-host-live";
    std::filesystem::remove_all(base);
    const std::string root = (base / "sessions").string();
    const std::string work = (base / "work").string();
    std::filesystem::create_directories(work);
    const std::string manifest = writeExtensionManifest(base, "mocktools", kMockToolsBundle);
    const std::string builtins = builtinsManifestPath();
    check(std::filesystem::exists(builtins), "tui_host.live.builtins_manifest_present");
    if (!std::filesystem::exists(builtins)) return;
    TinySseServer server;
    ScopedEnv goBase("OPENCODE_GO_BASE", "http://127.0.0.1:1");
    ScopedEnv zenBase("OPENCODE_ZEN_BASE", "http://127.0.0.1:1");

    const std::string sessionId = "0190f0e0-0000-7000-8000-0000000000cd";
    {
        SessionStore store(root);
        check(store.createSession(sessionId, 1700000000000LL).has_value(),
              "tui_host.live.create_session");
        auto session = store.openWritable(sessionId);
        check(session.has_value(), "tui_host.live.open_writable");
        if (session) {
            const Json meta =
                objectOf({{"sessionId", Json(sessionId)},
                          {"title", Json("Live TUI Session")},
                          {"cwd", Json(work)},
                          {"writableRoots", Json(thinking::kernel::arrayOf({Json(work)}))},
                          {"accessMode", Json("full")},
                          {"approvalMode", Json("ask")},
                          {"createdAt", Json(1700000000000LL)}});
            const Json agent = objectOf({{"provider", Json("mock")},
                                         {"model", Json("mock-model")},
                                         {"effort", Json("medium")},
                                         {"extensions", Json::array()}});
            const Json llm = objectOf(
                {{"url", Json(server.url("/v1/messages"))}, {"wire", Json("anthropic-messages")}});
            const auto committed =
                session->commit({Op{DocOp{"meta", 1, meta}}, Op{DocOp{"agent", 1, agent}},
                                 Op{DocOp{"x.generation.llm", 1, llm}}});
            check(committed.has_value(), "tui_host.live.fixture_commit");
        }
    }

    auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
    thinking::tui::TuiLaunchOptions options;
    options.sessions_root = root;
    options.cwd = work;
    options.extensions_dir = manifest;
    options.builtins_bundle_path = builtins;
    std::string error;
    check(app->start(options, &error), "tui_host.live.start");
    rtxui::TimelineScreen screen(app, 108, 34);
    screen.Advance(0);
    check(app->session_title == "Live TUI Session", "tui_host.live.session_title");

    screen.Input("hello\r");
    screen.Advance(0);
    const bool sawLive =
        pumpUntil(screen, [&] { return app->streaming && app->live_text == "strea"; }, 120);
    check(sawLive, "tui_host.live.live_patch_partial_visible");
    if (sawLive) check(hasText(screen.Text(), "strea"), "tui_host.live.live_patch_rendered");
    check(pumpUntil(
              screen,
              [&] {
                  return !app->streaming && app->run_status == "idle" &&
                         hasAssistantBody(*app, "streamed reply");
              },
              200),
          "tui_host.live.assistant_commit_text");
    check(hasText(screen.Text(), "streamed reply"), "tui_host.live.assistant_text_rendered");
    bool sawStreamingUser = false;
    for (const auto &row : app->chat_rows) {
        if (row.kind == "user" && row.body == "hello" && !row.show_who) sawStreamingUser = true;
    }
    check(sawStreamingUser, "tui_host.live.user_row_rendered");

    screen.Input("write file\r");
    screen.Advance(0);
    const bool sawGate =
        pumpUntil(screen, [&] { return app->gate_active && app->run_status == "waiting"; }, 250);
    check(sawGate, "tui_host.live.approval_gate_shown");
    if (!sawGate) {
        app->shutdown();
        return;
    }
    check(app->gate_tool == "MockWrite" && app->gate_args.contains("/b") && !app->gate_key.empty(),
          "tui_host.live.approval_gate_fields");
    check(hasText(screen.Text(), "审批请求") && hasText(screen.Text(), "MockWrite"),
          "tui_host.live.approval_gate_rendered");
    screen.Input("y");
    screen.Advance(0);
    check(pumpUntil(
              screen,
              [&] {
                  return !app->gate_active && app->run_status == "idle" &&
                         hasAssistantBody(*app, "write complete");
              },
              300),
          "tui_host.live.approval_allow_finishes");
    bool sawToolResult = false;
    for (const auto &row : app->chat_rows) {
        if (row.kind == "tool" && row.who == "MockWrite" && row.badge == "✓" &&
            row.detail == "wrote:/b") {
            sawToolResult = true;
        }
    }
    check(sawToolResult, "tui_host.live.tool_result_rendered");
    app->shutdown();
}

}  // namespace

int main() {
    testInstanceLockAndBackendConflict();
    testRealSlashCommandsAndState();
    testRealTranscriptRendering();
    testRealLoadEarlier();
    testStartupSessionSelection();
    testRealLoginEventsAndCancel();
    testRealStreamingAndApproval();
    return g_fail == 0 ? 0 : 1;
}
