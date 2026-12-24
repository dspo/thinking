#include <cstdio>
#include <rtxui/rtxui.hpp>
#include <string>
#include <string_view>

#include "demo/app.h"

namespace {

int g_fail = 0;

void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

bool hasText(const std::string &screen, std::string_view needle) { return screen.contains(needle); }

void advanceFor(rtxui::TimelineScreen &screen, int milliseconds) {
    for (int elapsed = 0; elapsed < milliseconds; elapsed += 50) {
        screen.Advance(50);
    }
}

void sendEscape(rtxui::TimelineScreen &screen) {
    screen.Input("\x1b");
    screen.Advance(120);  // TimelineScreen 需越过 Escape 序列歧义等待窗口。
}

int lineOf(const std::string &text, std::string_view needle) {
    std::size_t start = 0;
    int line = 0;
    while (start <= text.size()) {
        const std::size_t end = text.find('\n', start);
        const std::string_view row(text.data() + start,
                                   (end == std::string::npos ? text.size() : end) - start);
        if (row.contains(needle)) return line;
        if (end == std::string::npos) break;
        start = end + 1;
        ++line;
    }
    return -1;
}

void testStreamingAndApproval() {
    auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
    app->applyDemoState("empty");
    rtxui::TimelineScreen screen(app, 108, 34);
    screen.Advance(0);
    check(hasText(screen.Text(), "What should we build?"), "tui.empty_state");

    screen.Input("write tests\r");
    check(app->streaming, "tui.streaming_started");
    check(hasText(screen.Text(), "streaming"), "tui.streaming_visible");
    check(app->run_status == "running", "tui.streaming_status_running");
    advanceFor(screen, 4000);
    check(!app->streaming, "tui.stream_finished");
    check(app->gate_active, "tui.gate_triggered_after_stream");
    check(hasText(screen.Text(), "审批请求"), "tui.gate_visible");
    check(hasText(screen.Text(), "npm test"), "tui.gate_args");
    check(app->run_status == "waiting", "tui.gate_status_waiting");

    screen.Input("y");
    check(!app->gate_active, "tui.gate_approved");
    check(hasText(screen.Text(), "Tests are green"), "tui.gate_approved_appends_row");
    check(app->run_status == "idle", "tui.gate_approved_idle");
    check(hasText(screen.Text(), "已允许 Bash"), "tui.gate_approved_toast");

    screen.Input("hello\r");
    check(app->streaming, "tui.second_stream_started");
    advanceFor(screen, 5000);
    check(!app->streaming && !app->gate_active, "tui.second_stream_finished_without_gate");
    check(app->run_status == "idle", "tui.second_stream_idle");
    check(app->chat_rows.size() >= 6, "tui.second_stream_committed_rows");
    const std::string committed = app->chat_rows.back().body;
    check(!committed.empty() && committed.contains("Got it"), "tui.second_stream_assistant_text");

    // 流式中 Esc 中止 + runFailure；随后重新输入不应残留旧草稿。
    screen.Input("slow\r");
    check(app->streaming, "tui.abort_stream_started");
    sendEscape(screen);
    check(!app->streaming, "tui.esc_aborts_stream");
    check(app->run_status == "idle", "tui.esc_abort_idle");
    check(app->has_failure && app->failure_text == "aborted (mock)", "tui.esc_abort_failure");
    check(hasText(screen.Text(), "runFailure=aborted"), "tui.esc_abort_row_visible");
    screen.Input("next");
    check(app->draft == "next", "tui.input_clean_after_abort");
    screen.Input("\x1b");
    screen.Advance(120);

    // 队列：运行中 Enter 排队 follow_up，Ctrl+G steer，完成后自动投递。
    app->applyDemoState("empty");
    screen.Input("\x02");
    screen.Input("\x02");  // 触发一次输入/重绘，让外部 applyDemoState 生效且保持侧栏。
    screen.Input("first\r");
    advanceFor(screen, 500);
    screen.Input("queued follow up\r");
    check(app->queue_items.size() == 1 && app->queue_items[0].kind == "follow_up",
          "tui.busy_enter_queues_follow_up");
    check(hasText(screen.Text(), "队列"), "tui.queue_panel_visible");
    screen.Input("steer now");
    check(app->draft == "steer now", "tui.input_clean_after_queue_submit");
    screen.Input("\x07");
    check(app->queue_items.size() == 2 && app->queue_items[1].kind == "steer",
          "tui.ctrl_g_queues_steer");
    check(app->queue_items[1].content == "steer now", "tui.steer_content");
    check(hasText(screen.Text(), "steer now"), "tui.steer_queue_visible");
    advanceFor(screen, 12000);
    check(app->queue_items.empty(), "tui.queue_drained");
    check(app->run_status == "idle" && !app->streaming, "tui.queue_turns_finished_idle");
    bool sawQueuedFollowUp = false;
    bool sawQueuedSteer = false;
    for (const auto &row : app->chat_rows) {
        if (row.kind == "user" && row.body == "queued follow up") sawQueuedFollowUp = true;
        if (row.kind == "user" && row.body == "steer now") sawQueuedSteer = true;
    }
    check(sawQueuedFollowUp && sawQueuedSteer, "tui.queue_items_delivered_as_user_rows");
}

void testUiSurfaces() {
    auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
    rtxui::TimelineScreen screen(app, 108, 34);
    screen.Advance(0);
    const std::string text = screen.Text();
    check(hasText(text, "thinking"), "tui.chat_header");
    check(hasText(text, "Todo"), "tui.sidebar_todo");
    check(hasText(text, "Tasks"), "tui.sidebar_tasks");
    check(hasText(text, "opencode-go/glm-5.2"), "tui.model_status");
    check(hasText(text, "RTXUI prototype"), "tui.prototype_tag");

    // 斜杠命令面板 + 过滤。
    screen.Input("/model\r");
    screen.Advance(0);
    check(app->show_model_picker, "tui.slash_opens_model_picker");
    check(hasText(screen.Text(), "选择模型"), "tui.model_dialog_visible");
    screen.Input("kimi");
    screen.Advance(0);
    check(app->model_rows.size() == 1, "tui.model_filter_by_typing");
    screen.Input("\r");
    screen.Advance(0);
    check(!app->show_model_picker, "tui.model_picked_closes_dialog");
    check(app->session_model == "Kimi K2.5", "tui.model_picked_updates_session");
    check(hasText(screen.Text(), "Kimi K2.5"), "tui.model_picked_topbar");

    // 弹层关闭后 composer 重新获得焦点，键盘输入继续进入 draft。
    screen.Input("hello");
    check(app->draft == "hello", "tui.composer_refocus_after_modal");
    sendEscape(screen);
    check(app->draft.empty(), "tui.esc_clears_draft");

    // Ctrl+P 命令面板。
    screen.Input("\x10");
    screen.Advance(0);
    check(app->show_palette, "tui.ctrl_p_opens_palette");
    check(hasText(screen.Text(), "命令面板"), "tui.palette_visible");
    screen.Input("sidebar");
    screen.Advance(0);
    screen.Input("\r");
    screen.Advance(0);
    check(!app->show_palette, "tui.palette_runs_command");
    check(!app->sidebar_open, "tui.palette_toggled_sidebar");
    screen.Input("\x02");
    check(app->sidebar_open, "tui.ctrl_b_toggles_sidebar");

    // 会话列表。
    screen.Input("\x0f");
    screen.Advance(0);
    check(app->show_sessions, "tui.ctrl_o_opens_sessions");
    check(hasText(screen.Text(), "会话列表"), "tui.sessions_visible");
    screen.Input("flaky");
    screen.Advance(0);
    check(app->session_rows.size() == 1, "tui.sessions_filter");
    screen.Input("\r");
    screen.Advance(0);
    check(!app->show_sessions, "tui.session_opened");
    check(app->session_title == "Fix flaky websocket reconnect test", "tui.session_title_updated");

    // 登录卡 form → API Key 输入 → device code → success。
    screen.Input("/login\r");
    screen.Advance(0);
    check(app->login_visible && app->login_kind == 1, "tui.login_form_visible");
    check(hasText(screen.Text(), "OpenCode 登录"), "tui.login_form_text");
    screen.Input("j");
    check(app->login_selected == 1, "tui.login_selection_moves");
    screen.Input("a");
    screen.Advance(0);
    check(app->login_api_key_open, "tui.login_api_key_open");
    screen.Input("sk-test");
    check(app->login_api_key == "sk-test", "tui.login_api_key_typed");
    sendEscape(screen);
    check(!app->login_api_key_open, "tui.login_api_key_escape_closes");
    screen.Input("\r");
    check(app->login_kind == 2, "tui.login_device_code_state");
    check(hasText(screen.Text(), "WXYZ-4821"), "tui.login_code_visible");
    screen.Input("c");
    check(app->login_copied, "tui.login_copy_code");
    screen.Input("o");
    screen.Advance(0);
    check(hasText(screen.Text(), "打开登录链接"), "tui.login_open_uri_toast");
    screen.Input("\r");
    check(app->login_kind == 3, "tui.login_success_state");
    check(hasText(screen.Text(), "已登录"), "tui.login_success_text");
    sendEscape(screen);
    check(!app->login_visible, "tui.login_closed");
    screen.Input("x");
    check(app->draft == "x", "tui.composer_refocus_after_login");
    sendEscape(screen);

    // 检查面板（leader Ctrl+X i）与标签切换。
    screen.Input("\x18i");
    screen.Advance(0);
    check(app->show_inspect, "tui.leader_opens_inspect");
    check(hasText(screen.Text(), "检查面板"), "tui.inspect_visible");
    screen.Input("2");
    screen.Advance(0);
    check(app->inspect_tab == 1, "tui.inspect_tab_switch");
    check(hasText(screen.Text(), "meta"), "tui.inspect_tab_rendered");
    sendEscape(screen);
    check(!app->show_inspect, "tui.inspect_closed");

    // 帮助。
    screen.Input("/help\r");
    screen.Advance(0);
    check(app->show_help, "tui.help_open");
    check(hasText(screen.Text(), "快捷键与命令"), "tui.help_visible");
    sendEscape(screen);
    check(!app->show_help, "tui.help_closed");

    // 子代理只读视图：点击侧栏链接打开，Esc 返回。
    const std::string withSidebar = screen.Text();
    const int subLine = lineOf(withSidebar, "查看子代理会话");
    check(subLine >= 0, "tui.subagent_link_visible");
    if (subLine >= 0) {
        screen.Click(84, subLine);
        screen.Advance(0);
        check(app->show_subagent, "tui.subagent_open");
        check(hasText(screen.Text(), "子代理会话（只读）"), "tui.subagent_dialog_visible");
        check(hasText(screen.Text(), "backoff.ts"), "tui.subagent_content");
        sendEscape(screen);
        check(!app->show_subagent, "tui.subagent_closed");
    }

    // 审批拒绝路径。
    app->applyDemoState("approval");
    screen.Input("\x02");
    screen.Input("\x02");
    check(app->gate_active, "tui.demo_approval_gate");
    screen.Input("n");
    check(!app->gate_active, "tui.gate_denied");
    check(hasText(screen.Text(), "denied"), "tui.gate_denied_row");

    // Ctrl+C 空输入退出回调；Ctrl+C 运行中中止。
    bool quit = false;
    app->on_quit = [&quit] { quit = true; };
    app->applyDemoState("streaming");
    screen.Input("\x02");
    screen.Input("\x02");
    screen.Input("\x03");
    check(!app->streaming && !quit, "tui.ctrl_c_aborts_when_busy");
    app->draft.clear();
    screen.Input("\x03");
    check(quit, "tui.ctrl_c_empty_quits");
}

void testMouseRowToggle() {
    auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
    rtxui::TimelineScreen screen(app, 108, 34);
    screen.Advance(0);
    const std::string text = screen.Text();
    const int toolLine = lineOf(text, "Read src/api/client.ts");
    check(toolLine >= 0, "tui.tool_line_visible");
    if (toolLine < 0) return;
    screen.Click(10, toolLine);
    screen.Advance(0);
    check(app->chat_rows.size() > 3 && app->chat_rows[3].expanded, "tui.click_expands_tool");
    check(hasText(screen.Text(), "export async function request"), "tui.tool_detail_visible");
    screen.Click(10, toolLine);
    screen.Advance(0);
    check(!app->chat_rows[3].expanded, "tui.click_collapses_tool");
}

}  // namespace

int main() {
    testStreamingAndApproval();
    testUiSurfaces();
    testMouseRowToggle();
    return g_fail == 0 ? 0 : 1;
}
