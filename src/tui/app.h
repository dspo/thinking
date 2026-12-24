#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <rtxui/rtxui.hpp>
#include <set>
#include <string>
#include <vector>

#include "backend.h"
#include "model.h"

namespace thinking::tui {

// RTXUI 原型：完整呈现生产 TUI 的布局与交互（mock 数据与本地定时器；
// 通过批准后再把动作处理接到 thinking::Host / 视图协议）。
class TuiApp : public rtxui::Component<TuiApp> {
public:
    TuiApp();
    ~TuiApp() override;
    TuiApp(const TuiApp &) = delete;
    TuiApp &operator=(const TuiApp &) = delete;

    std::string_view view;
    std::function<void()> on_quit;

    // 正式模式：持有 sessionsRoot 单实例锁并连接 thinking::Host。
    [[nodiscard]] bool start(const TuiLaunchOptions &options, std::string *error);
    void shutdown();

    // ---- 顶部状态栏 ----
    std::string session_title;
    std::string session_cwd;
    std::string session_provider;
    std::string session_model;
    std::string session_effort;
    std::string context_label;
    std::string cache_label;
    std::string cost_label;
    std::string run_status;

    // ---- 转录 ----
    std::vector<ChatRow> chat_rows;
    std::string live_text;
    std::string live_thinking;
    bool streaming = false;

    // ---- 侧栏 / 面板 ----
    bool sidebar_open = true;
    std::vector<TodoRow> todo_rows;
    std::vector<TaskRow> task_rows;

    // ---- Composer / 队列 / 审批 ----
    std::string draft;
    int draft_epoch = 0;  // 程序化清空/回填输入框时递增，确保一次 burst 内也能刷新 textarea。
    std::vector<QueueItem> queue_items;
    std::vector<CommandItem> slash_rows;
    bool gate_active = false;
    std::string gate_tool;
    std::string gate_args;
    std::string gate_key;
    bool has_failure = false;
    std::string failure_text;

    // ---- 弹层 ----
    bool show_help = false;
    bool show_model_picker = false;
    bool show_sessions = false;
    bool show_palette = false;
    bool show_inspect = false;
    bool show_subagent = false;

    std::vector<ModelItem> model_items;
    std::vector<ModelItem> model_rows;
    std::string model_filter;
    int model_selected = 0;
    std::string current_model_key;

    std::vector<SessionItem> session_items;
    std::vector<SessionItem> session_rows;
    std::string session_filter;
    int session_selected = 0;

    std::vector<CommandItem> command_items;
    std::vector<CommandItem> command_rows;
    std::string command_filter;
    int command_selected = 0;

    std::vector<InspectListItem> inspect_tasks;
    std::vector<InspectListItem> inspect_docs;
    std::vector<InspectListItem> inspect_recipe;
    std::vector<InspectListItem> inspect_events;
    int inspect_tab = 0;

    std::vector<ChatRow> subagent_rows;
    std::string subagent_title;

    std::vector<HelpItem> help_items;

    // ---- 登录（mock OpenCode 设备流/API Key 卡片）----
    bool login_visible = false;
    int login_kind =
        0;  // 0 hidden / 1 form / 2 code / 3 success / 4 error / 5 cancelled / 6 expired
    int login_selected = 0;
    bool login_api_key_open = false;
    std::string login_api_key;
    std::string login_provider_id;
    std::string login_provider_label_value;
    std::string login_user_code;
    std::string login_uri;
    std::string login_account;
    std::string login_error;
    bool login_copied = false;
    std::vector<LoginProviderRow> login_providers;

    // ---- Toast ----
    bool show_toast = false;
    std::string toast_message;

    // ---- 模板使用的事件处理（全部 public + Bind）----
    void ToggleSidebar();
    void OpenHelp();
    void CloseHelp();
    void OpenSessions();
    void CloseSessions();
    void OpenPalette();
    void ClosePalette();
    void OpenModels();
    void CloseModels();
    void OpenInspect();
    void CloseInspect();
    void SetInspectTab(int tab);
    void OpenSubagent();
    void CloseSubagent();
    void OpenLogin();
    void CloseLogin();

    void ToggleRow(int index);
    void RetryUncertain(int index);
    void SkipUncertain(int index);
    void ToggleTodo(int index);

    void SubmitComposer();
    void AbortRun();
    void ApproveGate();
    void DenyGate();

    void PickModel(int index);
    void RefreshModels();
    void ApplyModelFilter();
    void OpenSession(int index);
    void NewMockSession();
    void RunPaletteCommand(int index);
    void CompleteSlash(int index);

    void LoginPickProvider(int index);
    void LoginStartSelected();
    void LoginToggleApiKey();
    void LoginRefreshForm();
    void LoginSubmitApiKey();
    void LoginCancelApiKey();
    void LoginCopyCode();
    void LoginOpenUri();
    void LoginCancel();
    void LoginRetry();
    void LoadEarlier();
    void ToggleSubagentRow(int index);

    // ---- 计算属性（模板直接引用）----
    [[nodiscard]] bool liveVisible() const;
    [[nodiscard]] bool hasLiveThinking() const;
    [[nodiscard]] bool emptyConversation() const;
    [[nodiscard]] bool hasQueue() const;
    [[nodiscard]] bool composerActive() const;
    [[nodiscard]] std::string composerDisabledText() const;
    [[nodiscard]] std::string composerHint() const;
    [[nodiscard]] std::string statusClass() const;
    [[nodiscard]] bool hasSlashRows() const;
    [[nodiscard]] bool hasRunFailure() const;
    [[nodiscard]] std::string failurePanelClass() const;
    [[nodiscard]] std::string queuePanelClass() const;
    [[nodiscard]] std::string gatePanelClass() const;
    [[nodiscard]] std::string slashPanelClass() const;
    [[nodiscard]] std::string modelCountLabel() const;
    [[nodiscard]] std::string modelStatusText() const;
    [[nodiscard]] std::string sidebarFooterText() const;
    [[nodiscard]] std::string loadEarlierClass() const;
    [[nodiscard]] std::string inspectTabTasksClass() const;
    [[nodiscard]] std::string inspectTabDocsClass() const;
    [[nodiscard]] std::string inspectTabRecipeClass() const;
    [[nodiscard]] std::string inspectTabEventsClass() const;
    [[nodiscard]] bool inspectTabTasks() const;
    [[nodiscard]] bool inspectTabDocs() const;
    [[nodiscard]] bool inspectTabRecipe() const;
    [[nodiscard]] bool inspectTabEvents() const;

    [[nodiscard]] bool loginIsForm() const;
    [[nodiscard]] bool loginIsCode() const;
    [[nodiscard]] bool loginIsSuccess() const;
    [[nodiscard]] bool loginIsError() const;
    [[nodiscard]] bool loginIsCancelled() const;
    [[nodiscard]] bool loginIsExpired() const;
    [[nodiscard]] std::string loginTitle() const;
    [[nodiscard]] std::string loginProviderLabel() const;
    [[nodiscard]] std::string loginProviderStatus() const;
    [[nodiscard]] std::string loginCodeHint() const;

    // ---- RTXUI 生命周期 ----
    bool Digest() override;
    bool OnEvent(rtxui::Event event) override;

    // 原型启动状态（CLI --demo 使用）。
    void applyDemoState(const std::string &name);

private:
    [[nodiscard]] bool isReal() const;
    bool submitHost(const std::string &command, Json args, Json *result = nullptr,
                    std::string *error = nullptr);
    bool submitHostAsync(const std::string &command, Json args);
    bool invokeAsync(const std::string &commandName, Json args = Json::object());
    void schedulePoll();
    void pollHost();
    void handleHostEvent(const Json &event);
    void refreshRealState();
    std::vector<ChatRow> buildRowsFromEntries(const std::vector<Json> &entries,
                                              const std::set<std::string> &expanded);
    void rebuildSubagentRows();
    void rebuildInspect();
    void openSessionById(const std::string &sessionId, std::string *error);
    void executeSlashReal(const std::string &name, const std::string &arg);
    void loadModelsFromEvent(const Json &payload);
    void applyLoginEvent(const Json &payload);
    void refreshLoginFormState();
    std::string findSubagentSession() const;
    void requestCatalog();

    void bindAll();
    void seedMockData();
    void rebuildDerived();
    void showToast(std::string message);
    void scrollTranscriptToBottom();
    void scrollTranscriptBy(int delta);
    void startMockStream(std::string prompt);
    void streamTick(int generation);
    void finishMockStream();
    void queueInput(std::string kind, std::string text);
    void deliverQueuedInput();
    void handleComposerEnter();
    void handleLeaderKey(rtxui::Event::Keyboard key);
    void executeSlashCommand(const std::string &input);
    bool handleModalKey(rtxui::Event event, rtxui::Event::Keyboard key);
    bool handleGlobalKey(rtxui::Event event, rtxui::Event::Keyboard key);
    void changeModelByKey(int delta);
    void changeSessionByKey(int delta);
    void changeCommandByKey(int delta);
    void changeLoginSelection(int delta);
    void filterModelsRows();
    void filterSessionsRows();
    void filterCommandsRows();
    void filterSlashRows();
    void refreshLoginProviders();
    void setLoginKind(int kind);
    void closeAllDemos();

    std::vector<std::string> stream_chunks;
    std::size_t stream_chunk_index = 0;
    int stream_generation = 0;
    bool next_stream_needs_gate = true;
    std::vector<std::string> prompt_history;
    int history_index = -1;
    std::string history_stash;
    bool leader_pending = false;
    int queued_seq = 0;
    int row_seq = 0;
    bool pending_scroll_bottom = true;
    std::unique_ptr<TuiBackend> backend_;
    std::set<std::string> expanded_ids_;
    std::set<std::string> expanded_subagent_ids_;
    std::string launch_cwd_;
    std::string launch_model_;
    std::string launch_provider_;
    int poll_generation = 0;
    bool poll_scheduled = false;
    bool model_catalog_loaded = false;
    std::string model_catalog_error;
};

}  // namespace thinking::tui
