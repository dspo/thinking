#include "app.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace thinking::tui {

namespace {

const char *const kView = R"html(
<div class="app">
  <header class="topbar">
    <div class="brand">
      <span class="brand-mark">◆</span>
      <span class="brand-name">thinking</span>
    </div>
    <span class="sep">│</span>
    <span class="session-title">{session_title}</span>
    <span class="spacer"></span>
    <span class="pill pill-model" onclick="OpenModels">{modelStatusText}</span>
    <span class="pill">ctx {context_label}</span>
    <span class="{statusClass}">{run_status}</span>
    <button class="ghost-btn" onclick="ToggleSidebar" tabindex="-1">▤</button>
    <button class="ghost-btn" onclick="OpenHelp" tabindex="-1">?</button>
  </header>

  <div class="body">
    <main class="main-pane">
      <div class="transcript" id="transcript">
        <div class="{loadEarlierClass}" onclick="LoadEarlier">↑ 加载更早</div>
        <if condition="{emptyConversation}">
          <div class="empty-state">
            <div class="empty-logo">◆ thinking</div>
            <div class="empty-title">What should we build?</div>
            <div class="empty-sub">在下方输入消息开始对话；输入 / 打开命令，Ctrl+P 打开命令面板，F1 查看全部快捷键。</div>
            <div class="empty-tips">
              <span class="tip">Enter 发送</span>
              <span class="tip">Shift+Enter 换行</span>
              <span class="tip">Ctrl+G steer</span>
              <span class="tip">Ctrl+C 中止 / 退出</span>
            </div>
          </div>
        </if>
        <for each="{chat_rows}" as="row" key="{row.id}">
          <div class="msg {row.css_class}" id="{row.id}" onclick="ToggleRow({$index})">
            <div class="msg-head" if="{row.has_head}">
              <span class="msg-badge" if="{row.has_badge}">{row.badge}</span>
              <span class="{row.who_class}" if="{row.show_who}">{row.who}</span>
              <span class="msg-meta" if="{row.has_meta}">{row.meta}</span>
              <span class="msg-chevron" if="{row.expandable}">{row.expand_label}</span>
            </div>
            <div class="msg-body" if="{row.show_body}">{row.body}</div>
            <div class="msg-detail" if="{row.expanded}">{row.detail}</div>
            <div class="uncertain-actions" if="{row.is_uncertain}">
              <button onclick="RetryUncertain({$index})" tabindex="-1">↻ retry</button>
              <button onclick="SkipUncertain({$index})" tabindex="-1">→ skip</button>
            </div>
          </div>
        </for>
        <if condition="{liveVisible}">
          <div class="msg msg-assistant live-msg">
            <div class="msg-head">
              <span class="msg-badge live-badge">● streaming</span>
            </div>
            <div class="live-thinking" if="{hasLiveThinking}">✻ {live_thinking}</div>
            <div class="msg-body">{live_text}<span class="cursor">▍</span></div>
          </div>
        </if>
      </div>

      <div class="{failurePanelClass}">✘ 模型运行失败 · {failure_text}</div>

      <div class="{queuePanelClass}">
        <div class="queue-title">队列 · 待处理输入</div>
        <for each="{queue_items}" as="item" key="{item.id}">
          <div class="queue-row {item.css_class}">
            <span class="queue-kind">{item.kind}</span>
            <span class="queue-text">{item.content}</span>
          </div>
        </for>
      </div>

      <div class="{gatePanelClass}">
        <div class="gate-head">
          <span class="gate-title">⚠ 审批请求</span>
          <span class="gate-tool">{gate_tool}</span>
          <span class="gate-key">{gate_key}</span>
        </div>
        <pre class="gate-args">{gate_args}</pre>
        <div class="gate-actions">
          <button class="btn-allow" onclick="ApproveGate" tabindex="-1">y / Enter  允许</button>
          <button class="btn-deny" onclick="DenyGate" tabindex="-1">n / Esc  拒绝</button>
        </div>
      </div>

      <div class="{slashPanelClass}">
        <for each="{slash_rows}" as="cmd" key="{cmd.id}">
          <div class="slash-row {cmd.css_class}" onclick="CompleteSlash({$index})">
            <span class="slash-name">{cmd.usage}</span>
            <span class="slash-summary">{cmd.summary}</span>
          </div>
        </for>
      </div>

      <div class="composer-area">
        <if condition="{composerActive}">
          <textarea id="composer" value="{draft}" placeholder="输入消息，/ 使用命令… (Enter 发送 · Shift+Enter 换行)" autofocus=""/>
        </if>
        <else>
          <div class="composer-disabled">{composerDisabledText}</div>
        </else>
        <div class="composer-footer">
          <span class="composer-hint composer-hint-main">{composerHint}</span>
          <span class="spacer"></span>
          <span class="composer-hint composer-hint-side">Ctrl+P 面板 · F1 帮助</span>
        </div>
      </div>
    </main>

    <aside class="sidebar" if="{sidebar_open}">
      <div class="side-head">
        <div class="side-title">{session_title}</div>
        <div class="side-cwd">{session_cwd}</div>
      </div>
      <div class="side-section">
        <div class="section-label">会话</div>
        <div class="kv"><span class="kv-k">model</span><span class="kv-v">{modelStatusText}</span></div>
        <div class="kv"><span class="kv-k">effort</span><span class="kv-v">{session_effort}</span></div>
        <div class="kv"><span class="kv-k">status</span><span class="{statusClass}">{run_status}</span></div>
        <div class="kv"><span class="kv-k">context</span><span class="kv-v">{context_label}</span></div>
        <div class="kv"><span class="kv-k">cache</span><span class="kv-v">{cache_label}</span></div>
      </div>
      <div class="side-section">
        <div class="section-label">Todo</div>
        <for each="{todo_rows}" as="todo" key="{todo.id}">
          <div class="todo-row {todo.css_class}" onclick="ToggleTodo({$index})">
            <span class="todo-glyph">{todo.glyph}</span>
            <span class="todo-title">{todo.title}</span>
          </div>
        </for>
      </div>
      <div class="side-section">
        <div class="section-label">Tasks</div>
        <for each="{task_rows}" as="task" key="{task.id}">
          <div class="task-row">
            <span class="task-label">{task.label}</span>
            <span class="task-status {task.css_class}">{task.status}</span>
          </div>
        </for>
        <div class="side-link" onclick="OpenSubagent">▸ 查看子代理会话（只读）</div>
      </div>
      <div class="side-footer">{sidebarFooterText}</div>
    </aside>
  </div>

  <dialog open="{show_model_picker}" title="选择模型">
    <if condition="{show_model_picker}">
      <input value="{model_filter}" placeholder="筛选：名称 / provider / routeKey…" autofocus=""/>
    </if>
    <div class="pick-list">
      <for each="{model_rows}" as="m" key="{m.id}">
        <div class="pick-row {m.css_class}" onclick="PickModel({$index})">
          <span class="pick-mark">{m.current_mark}</span>
          <span class="pick-name">{m.name}</span>
          <span class="pick-meta">{m.route_key} · {m.meta}</span>
        </div>
      </for>
    </div>
    <div class="dialog-hint">{modelCountLabel} · ↑/↓ 选择 · Enter 切换 · Ctrl+R 刷新 · Esc 关闭</div>
  </dialog>

  <dialog open="{show_sessions}" title="会话列表">
    <if condition="{show_sessions}">
      <input value="{session_filter}" placeholder="筛选会话标题 / cwd / model…" autofocus=""/>
    </if>
    <div class="pick-list">
      <for each="{session_rows}" as="s" key="{s.id}">
        <div class="pick-row {s.css_class}" onclick="OpenSession({$index})">
          <span class="pick-mark">{s.current_mark}</span>
          <div class="session-row-main">
            <div class="session-row-title">{s.title}</div>
            <div class="session-row-sub">{s.cwd} · {s.model} · {s.updated}</div>
          </div>
        </div>
      </for>
    </div>
    <div class="dialog-hint">↑/↓ 选择 · Enter 打开 · 点击「新建」创建 · Esc 关闭</div>
    <div class="login-actions"><button onclick="NewMockSession" tabindex="-1">＋ 新建会话</button></div>
  </dialog>

  <dialog open="{show_palette}" title="命令面板">
    <if condition="{show_palette}">
      <input value="{command_filter}" placeholder="输入命令筛选…" autofocus=""/>
    </if>
    <div class="pick-list">
      <for each="{command_rows}" as="c" key="{c.id}">
        <div class="pick-row {c.css_class}" onclick="RunPaletteCommand({$index})">
          <span class="pick-name">{c.name}</span>
          <span class="pick-meta">{c.summary}</span>
        </div>
      </for>
    </div>
    <div class="dialog-hint">↑/↓ 选择 · Enter 运行 · Esc 关闭</div>
  </dialog>

  <dialog open="{show_help}" title="快捷键与命令">
    <div class="help-list">
      <for each="{help_items}" as="h" key="{h.id}">
        <div class="help-row">
          <span class="help-keys">{h.keys}</span>
          <span class="help-desc">{h.desc}</span>
        </div>
      </for>
    </div>
    <div class="dialog-hint">Esc / Enter 关闭</div>
  </dialog>

  <dialog open="{show_inspect}" title="检查面板">
    <div class="tab-bar">
      <button class="{inspectTabTasksClass}" onclick="SetInspectTab(0)" tabindex="-1">任务</button>
      <button class="{inspectTabDocsClass}" onclick="SetInspectTab(1)" tabindex="-1">文档</button>
      <button class="{inspectTabRecipeClass}" onclick="SetInspectTab(2)" tabindex="-1">Recipe</button>
      <button class="{inspectTabEventsClass}" onclick="SetInspectTab(3)" tabindex="-1">事件</button>
    </div>
    <div class="inspect-body">
      <if condition="{inspectTabTasks}">
        <for each="{inspect_tasks}" as="it" key="{it.id}">
          <div class="inspect-row {it.css_class}">{it.text}</div>
        </for>
      </if>
      <if condition="{inspectTabDocs}">
        <for each="{inspect_docs}" as="it" key="{it.id}">
          <div class="inspect-row {it.css_class}">{it.text}</div>
        </for>
      </if>
      <if condition="{inspectTabRecipe}">
        <for each="{inspect_recipe}" as="it" key="{it.id}">
          <div class="inspect-row {it.css_class}">{it.text}</div>
        </for>
      </if>
      <if condition="{inspectTabEvents}">
        <for each="{inspect_events}" as="it" key="{it.id}">
          <div class="inspect-row {it.css_class}">{it.text}</div>
        </for>
      </if>
    </div>
    <div class="dialog-hint">1-4 切换标签 · Esc 关闭</div>
  </dialog>

  <dialog open="{show_subagent}" title="子代理会话（只读）">
    <div class="subagent-title">{subagent_title}</div>
    <div class="subagent-transcript" id="subagent-transcript">
      <for each="{subagent_rows}" as="row" key="{row.id}">
        <div class="msg {row.css_class}" onclick="ToggleSubagentRow({$index})">
          <div class="msg-head" if="{row.has_head}">
            <span class="msg-badge" if="{row.has_badge}">{row.badge}</span>
            <span class="{row.who_class}" if="{row.show_who}">{row.who}</span>
            <span class="msg-meta" if="{row.has_meta}">{row.meta}</span>
            <span class="msg-chevron" if="{row.expandable}">{row.expand_label}</span>
          </div>
          <div class="msg-body" if="{row.show_body}">{row.body}</div>
          <div class="msg-detail" if="{row.expanded}">{row.detail}</div>
        </div>
      </for>
    </div>
    <div class="dialog-hint">只读视图 · Esc 返回</div>
  </dialog>

  <dialog open="{login_visible}" title="{loginTitle}">
    <if condition="{loginIsForm}">
      <div class="login-sub">选择 provider 发起 OpenCode 登录（设备流授权或 API Key）。</div>
      <for each="{login_providers}" as="p" key="{p.id}">
        <div class="pick-row {p.css_class}" onclick="LoginPickProvider({$index})">
          <span class="pick-name">{p.label}</span>
          <span class="pick-meta">{p.id} · {p.status}</span>
        </div>
      </for>
      <div class="login-actions">
        <button onclick="LoginStartSelected" tabindex="-1">Enter 发起登录</button>
        <button onclick="LoginToggleApiKey" tabindex="-1">a API Key</button>
        <button onclick="LoginRefreshForm" tabindex="-1">r 刷新</button>
        <button onclick="CloseLogin" tabindex="-1">Esc 关闭</button>
      </div>
      <if condition="{login_api_key_open}">
        <div class="login-api-row">
          <span class="login-api-label">API Key ({login_provider_id})</span>
          <input value="{login_api_key}" type="password" placeholder="粘贴 API Key…" autofocus=""/>
          <button onclick="LoginSubmitApiKey" tabindex="-1">提交</button>
          <button onclick="LoginCancelApiKey" tabindex="-1">收起</button>
        </div>
      </if>
    </if>
    <if condition="{loginIsCode}">
      <div class="login-sub">{loginProviderLabel}</div>
      <div class="login-code">{login_user_code}</div>
      <div class="login-uri">{login_uri}</div>
      <div class="login-actions">
        <button onclick="LoginCopyCode" tabindex="-1">c 复制验证码</button>
        <button onclick="LoginOpenUri" tabindex="-1">o 打开链接</button>
        <button onclick="LoginCancel" tabindex="-1">Esc 取消</button>
      </div>
      <div class="dialog-hint">{loginCodeHint}</div>
    </if>
    <if condition="{loginIsSuccess}">
      <div class="login-success">✓ 已登录 {loginProviderLabel}</div>
      <div class="login-account">{login_account}</div>
      <div class="login-actions">
        <button onclick="CloseLogin" tabindex="-1">Enter / Esc 关闭</button>
      </div>
    </if>
    <if condition="{loginIsError}">
      <div class="login-error">登录失败：{login_error}</div>
      <div class="login-actions">
        <button onclick="LoginRetry" tabindex="-1">r 重试</button>
        <button onclick="CloseLogin" tabindex="-1">Esc 关闭</button>
      </div>
    </if>
    <if condition="{loginIsCancelled}">
      <div class="login-sub">登录已取消</div>
      <div class="login-actions">
        <button onclick="LoginRetry" tabindex="-1">r 重新登录</button>
        <button onclick="CloseLogin" tabindex="-1">Esc 关闭</button>
      </div>
    </if>
    <if condition="{loginIsExpired}">
      <div class="login-error">登录已过期，请重新登录。</div>
      <div class="login-actions">
        <button onclick="LoginRetry" tabindex="-1">r 重新登录</button>
        <button onclick="CloseLogin" tabindex="-1">Esc 关闭</button>
      </div>
    </if>
  </dialog>

  <toast open="{show_toast}" duration="2400">{toast_message}</toast>
</div>

<style>
  self {
    --bg: rgb(15, 17, 23);
    --panel: rgb(22, 26, 35);
    --panel-hi: rgb(28, 33, 45);
    --border: rgb(46, 54, 70);
    --border-hi: rgb(70, 83, 106);
    --text: rgb(215, 222, 233);
    --muted: rgb(126, 137, 156);
    --accent: rgb(122, 162, 247);
    --green: rgb(158, 206, 106);
    --yellow: rgb(224, 175, 104);
    --orange: rgb(255, 158, 100);
    --red: rgb(247, 118, 142);
    --purple: rgb(187, 154, 247);
    --cyan: rgb(125, 207, 255);

    display: flex;
    flex-direction: column;
    width: 100%;
    height: 100%;
    background-color: var(--bg);
    color: var(--text);
  }

  .app {
    display: flex;
    flex-direction: column;
    width: 100%;
    height: 100%;
    background-color: var(--bg);
    color: var(--text);
  }

  .topbar {
    display: flex;
    flex-direction: row;
    align-items: center;
    gap: 1;
    height: 1;
    padding: 0 1;
    background-color: var(--panel);
    flex-shrink: 0;
    overflow: hidden;
    white-space: nowrap;
  }
  .topbar .pill, .topbar .sep, .topbar .brand, .topbar .status, .topbar .ghost-btn {
    flex-shrink: 0;
    white-space: nowrap;
  }
  .brand {
    display: flex;
    flex-direction: row;
    gap: 1;
    color: var(--accent);
    font-weight: bold;
  }
  .brand-mark {
    color: var(--accent);
  }
  .brand-name {
    color: var(--text);
    font-weight: bold;
  }
  .sep {
    color: var(--border-hi);
  }
  .session-title {
    color: var(--text);
    font-weight: bold;
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
    min-width: 0;
    flex-shrink: 1;
  }
  .spacer {
    flex-grow: 1;
  }
  .pill {
    color: var(--muted);
    padding: 0 1;
  }
  .pill-model {
    color: var(--cyan);
  }
  .ghost-btn {
    border: none;
    background-color: transparent;
    color: var(--muted);
    padding: 0 1;
  }
  .ghost-btn:hover, .ghost-btn:focus {
    color: var(--text);
    background-color: var(--panel-hi);
  }
  .status {
    padding: 0 1;
  }
  .status-idle {
    color: var(--muted);
  }
  .status-running {
    color: var(--yellow);
    animation: pulse 1.2s infinite;
  }
  .status-waiting {
    color: var(--orange);
  }
  @keyframes pulse {
    0%, 100% { opacity: 1; }
    50% { opacity: 0.45; }
  }

  .body {
    display: flex;
    flex-direction: row;
    flex: 1 1 0;
    min-height: 0;
    overflow: hidden;
  }
  .main-pane {
    display: flex;
    flex-direction: column;
    flex: 1 1 0;
    height: 100%;
    min-width: 0;
    min-height: 0;
    overflow: hidden;
  }
  .transcript {
    display: flex;
    flex-direction: column;
    flex: 1 1 0;
    min-height: 0;
    overflow-y: scroll;
    scrollbar-color: var(--border-hi) var(--bg);
    scrollbar-width: none;
    padding: 1 2 0 2;
    gap: 1;
  }
  .load-earlier {
    color: var(--accent);
    padding: 0 1;
  }
  .empty-state {
    display: flex;
    flex-direction: column;
    align-items: center;
    justify-content: center;
    flex-grow: 1;
    min-height: 16;
    gap: 1;
    color: var(--muted);
  }
  .empty-logo {
    color: var(--accent);
    font-weight: bold;
  }
  .empty-title {
    color: var(--text);
    font-weight: bold;
  }
  .empty-sub {
    color: var(--muted);
  }
  .empty-tips {
    display: flex;
    flex-direction: row;
    gap: 2;
    margin-top: 1;
  }
  .tip {
    border: round;
    border-color: var(--border);
    padding: 0 1;
    color: var(--muted);
  }

  .msg {
    display: flex;
    flex-direction: column;
    gap: 0;
    padding: 0 1;
  }
  .msg-user {
    border-left: heavy;
    border-color: var(--cyan);
    background-color: rgb(18, 25, 35);
    padding-top: 0;
    padding-bottom: 0;
  }
  .msg-assistant {
    padding-left: 1;
  }
  .msg-thinking {
    border-left: heavy;
    border-color: var(--purple);
  }
  .msg-tool {
    border-left: heavy;
    border-color: var(--border-hi);
    background-color: rgb(19, 23, 31);
  }
  .msg-tool-error {
    border-left: heavy;
    border-color: var(--red);
    background-color: rgb(35, 19, 24);
  }
  .msg-compaction {
    border-left: heavy;
    border-color: var(--border-hi);
    color: var(--muted);
  }
  .msg-system {
    border-left: heavy;
    border-color: var(--border);
    color: var(--muted);
  }
  .msg-uncertain {
    border: round;
    border-color: var(--yellow);
    background-color: rgb(38, 31, 20);
    padding: 0 2;
  }
  .msg-head {
    display: flex;
    flex-direction: row;
    gap: 1;
    align-items: center;
  }
  .who {
    font-weight: bold;
  }
  .who-user {
    color: var(--cyan);
  }
  .who-assistant {
    color: var(--green);
  }
  .who-thinking {
    color: var(--purple);
  }
  .who-tool {
    color: var(--yellow);
  }
  .who-tool_error {
    color: var(--red);
  }
  .who-compaction {
    color: var(--muted);
  }
  .who-system {
    color: var(--muted);
  }
  .who-uncertain {
    color: var(--yellow);
    font-weight: bold;
  }
  .msg-badge {
    color: var(--muted);
  }
  .live-badge {
    color: var(--yellow);
  }
  .msg-meta {
    color: var(--muted);
  }
  .msg-chevron {
    color: var(--muted);
  }
  .msg-body {
    white-space: pre-wrap;
    padding-left: 1;
  }
  .msg-detail {
    white-space: pre-wrap;
    color: var(--muted);
    background-color: rgb(12, 14, 19);
    border-top: solid;
    border-color: var(--border);
    padding: 0 1;
    margin-top: 0;
  }
  .live-thinking {
    color: var(--purple);
    padding-left: 1;
  }
  .cursor {
    color: var(--accent);
  }
  .uncertain-actions {
    display: flex;
    flex-direction: row;
    gap: 2;
    margin-top: 0;
  }

  .hidden {
    display: none;
  }
  .failure-strip {
    color: var(--red);
    background-color: rgb(38, 18, 24);
    padding: 0 2;
    flex-shrink: 0;
  }
  .queue-panel {
    border-top: solid;
    border-color: var(--border);
    background-color: var(--panel);
    padding: 0 2;
    flex-shrink: 0;
  }
  .queue-title {
    color: var(--muted);
  }
  .queue-row {
    display: flex;
    flex-direction: row;
    gap: 1;
  }
  .queue-kind {
    color: var(--yellow);
  }
  .queue-text {
    color: var(--text);
  }
  .queue-follow_up .queue-kind {
    color: var(--cyan);
  }

  .gate-card {
    border: round;
    border-color: var(--yellow);
    background-color: rgb(32, 27, 18);
    padding: 0 2;
    margin: 0 2;
    flex-shrink: 0;
  }
  .gate-head {
    display: flex;
    flex-direction: row;
    gap: 1;
    align-items: center;
  }
  .gate-title {
    color: var(--yellow);
    font-weight: bold;
  }
  .gate-tool {
    color: var(--text);
    font-weight: bold;
  }
  .gate-key {
    color: var(--muted);
  }
  .gate-args {
    color: var(--text);
    background-color: rgb(20, 17, 12);
    padding: 0 1;
    white-space: pre-wrap;
  }
  .gate-actions {
    display: flex;
    flex-direction: row;
    gap: 2;
  }

  .slash-panel {
    border-top: solid;
    border-color: var(--border);
    background-color: var(--panel);
    padding: 0 2;
    flex-shrink: 0;
  }
  .slash-row {
    display: flex;
    flex-direction: row;
    gap: 2;
  }
  .slash-name {
    color: var(--cyan);
  }
  .slash-summary {
    color: var(--muted);
  }
  .slash-active {
    background-color: var(--panel-hi);
  }

  .composer-area {
    display: flex;
    flex-direction: column;
    padding: 0 2 0 2;
    gap: 0;
    flex-shrink: 0;
  }
  textarea {
    width: 100%;
    height: 3;
    border: round;
    border-color: var(--border);
    background-color: var(--panel);
    color: var(--text);
    padding-left: 1;
    padding-right: 1;
    scrollbar-width: none;
  }
  textarea:focus {
    border-color: var(--accent);
  }
  textarea::part(placeholder) {
    color: var(--muted);
  }
  .composer-disabled {
    width: 100%;
    height: 3;
    border: round;
    border-color: var(--border);
    background-color: var(--panel);
    color: var(--muted);
    padding: 0 1;
  }
  .composer-footer {
    display: flex;
    flex-direction: row;
    gap: 1;
    align-items: center;
    height: 1;
    overflow: hidden;
    white-space: nowrap;
  }
  .composer-hint {
    color: var(--muted);
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
    min-width: 0;
  }
  .composer-hint-main {
    flex-shrink: 1;
  }
  .composer-hint-side {
    flex-shrink: 0;
  }

  .sidebar {
    width: 34;
    min-width: 34;
    max-width: 34;
    flex: 0 0 34;
    display: flex;
    flex-direction: column;
    gap: 1;
    padding: 1 1 0 2;
    background-color: var(--panel);
    border-left: solid;
    border-color: var(--border);
    overflow-y: scroll;
    scrollbar-width: none;
  }
  .side-head {
    display: flex;
    flex-direction: column;
    gap: 0;
  }
  .side-title {
    color: var(--text);
    font-weight: bold;
  }
  .side-cwd {
    color: var(--muted);
  }
  .side-section {
    display: flex;
    flex-direction: column;
    gap: 0;
  }
  .section-label {
    color: var(--muted);
    margin-bottom: 0;
    font-weight: bold;
  }
  .kv {
    display: flex;
    flex-direction: row;
    gap: 1;
  }
  .kv-k {
    width: 10;
    flex-shrink: 0;
    color: var(--muted);
  }
  .kv-v {
    color: var(--text);
  }
  .todo-row {
    display: flex;
    flex-direction: row;
    gap: 1;
  }
  .todo-glyph {
    color: var(--muted);
  }
  .todo-done {
    color: var(--muted);
  }
  .todo-done .todo-title {
    color: var(--muted);
    text-decoration: line-through;
  }
  .todo-active .todo-glyph {
    color: var(--yellow);
  }
  .todo-active .todo-title {
    color: var(--text);
    font-weight: bold;
  }
  .todo-pending .todo-title {
    color: var(--text);
  }
  .task-row {
    display: flex;
    flex-direction: row;
    gap: 1;
    justify-content: space-between;
  }
  .task-label {
    color: var(--text);
  }
  .task-status {
    color: var(--muted);
  }
  .task-running {
    color: var(--yellow);
  }
  .task-waiting {
    color: var(--orange);
  }
  .task-done {
    color: var(--green);
  }
  .side-link {
    color: var(--accent);
  }
  .side-footer {
    color: var(--muted);
    margin-top: 1;
    padding-bottom: 1;
  }

  dialog::part(dialog-box) {
    width: 78;
    max-width: 90;
    background-color: var(--panel);
    border-color: var(--border-hi);
  }
  dialog::part(dialog-title) {
    color: var(--text);
    font-weight: bold;
  }
  dialog::part(dialog-header) {
    border-color: var(--border);
  }
  input {
    width: 100%;
    background-color: var(--bg);
    color: var(--text);
    border: round;
    border-color: var(--border);
    padding-left: 1;
    padding-right: 1;
  }
  input:focus {
    border-color: var(--accent);
  }
  input::part(placeholder) {
    color: var(--muted);
  }
  .pick-list {
    display: flex;
    flex-direction: column;
    height: 14;
    overflow-y: scroll;
    scrollbar-width: none;
    border-top: solid;
    border-color: var(--border);
    margin-top: 1;
  }
  .pick-row {
    display: flex;
    flex-direction: row;
    gap: 1;
    padding: 0 1;
  }
  .pick-row:hover, .pick-row:focus {
    background-color: var(--panel-hi);
  }
  .pick-selected {
    background-color: rgb(35, 48, 82);
    color: var(--text);
  }
  .pick-mark {
    width: 2;
    color: var(--green);
  }
  .pick-name {
    color: var(--text);
    flex-shrink: 0;
  }
  .pick-meta {
    color: var(--muted);
    flex-shrink: 1;
  }
  .pick-current .pick-name {
    color: var(--green);
  }
  .pick-no-key .pick-name {
    color: var(--muted);
  }
  .session-row-main {
    display: flex;
    flex-direction: column;
    flex-grow: 1;
  }
  .session-row-title {
    color: var(--text);
  }
  .session-row-sub {
    color: var(--muted);
  }
  .dialog-hint {
    color: var(--muted);
    margin-top: 1;
  }
  .help-list {
    display: flex;
    flex-direction: column;
    gap: 0;
    height: 16;
    overflow-y: scroll;
    scrollbar-width: none;
  }
  .help-row {
    display: flex;
    flex-direction: row;
    gap: 2;
  }
  .help-keys {
    width: 22;
    flex-shrink: 0;
    color: var(--cyan);
  }
  .help-desc {
    color: var(--text);
    flex-grow: 1;
    min-width: 0;
  }
  .tab-bar {
    display: flex;
    flex-direction: row;
    gap: 1;
  }
  .tab-btn {
    border: solid;
    border-color: var(--border);
    background-color: var(--bg);
    color: var(--muted);
    padding: 0 2;
  }
  .tab-active {
    border-color: var(--accent);
    background-color: rgb(35, 48, 82);
    color: var(--text);
  }
  .inspect-body {
    display: flex;
    flex-direction: column;
    height: 14;
    overflow-y: scroll;
    scrollbar-width: none;
    margin-top: 1;
    border-top: solid;
    border-color: var(--border);
  }
  .inspect-row {
    color: var(--text);
  }
  .inspect-dim {
    color: var(--muted);
  }
  .inspect-ok {
    color: var(--green);
  }
  .inspect-warn {
    color: var(--yellow);
  }
  .subagent-title {
    color: var(--cyan);
  }
  .subagent-transcript {
    display: flex;
    flex-direction: column;
    gap: 1;
    height: 14;
    overflow-y: scroll;
    scrollbar-width: none;
    border-top: solid;
    border-color: var(--border);
    margin-top: 1;
  }
  .login-sub {
    color: var(--muted);
  }
  .login-code {
    color: var(--cyan);
    font-weight: bold;
  }
  .login-uri {
    color: var(--accent);
  }
  .login-success {
    color: var(--green);
    font-weight: bold;
  }
  .login-account {
    color: var(--text);
  }
  .login-error {
    color: var(--red);
  }
  .login-actions {
    display: flex;
    flex-direction: row;
    gap: 1;
    margin-top: 1;
  }
  .login-api-row {
    display: flex;
    flex-direction: row;
    gap: 1;
    align-items: center;
    margin-top: 1;
  }
  .login-api-label {
    color: var(--yellow);
  }

  button {
    border: solid;
    border-color: var(--border);
    background-color: var(--bg);
    color: var(--text);
    padding: 0 1;
    white-space: nowrap;
    flex-shrink: 0;
  }
  button:hover, button:focus {
    border-color: var(--accent);
    color: var(--accent);
  }
  button:active {
    background-color: var(--accent);
    color: var(--bg);
  }
  .btn-allow {
    border-color: var(--green);
    color: var(--green);
  }
  .btn-deny {
    border-color: var(--red);
    color: var(--red);
  }
  toast::part(toast) {
    border-color: var(--accent);
    background-color: var(--panel);
    color: var(--text);
  }
  @media (max-width: 96) {
    .sidebar {
      display: none;
    }
  }
</style>
)html";

std::string toLower(std::string text) {
    for (char &ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

std::vector<std::string> tokensOf(const std::string &text) {
    std::vector<std::string> tokens;
    std::string current;
    for (const char ch : text) {
        if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
            if (!current.empty()) {
                tokens.push_back(toLower(current));
                current.clear();
            }
        } else {
            current.push_back(ch);
        }
    }
    if (!current.empty()) tokens.push_back(toLower(current));
    return tokens;
}

bool allTokensMatch(const std::string &haystack, const std::vector<std::string> &tokens) {
    const std::string lower = toLower(haystack);
    return std::ranges::all_of(
        tokens, [&lower](const std::string &token) { return lower.contains(token); });
}

ChatRow makeRow(std::string id, std::string kind, std::string who, std::string body,
                std::string badge = {}, std::string meta = {}, std::string detail = {},
                bool expandable = false, bool showBody = true) {
    ChatRow row;
    row.id = std::move(id);
    row.kind = std::move(kind);
    row.who = std::move(who);
    row.body = std::move(body);
    row.badge = std::move(badge);
    row.meta = std::move(meta);
    row.detail = std::move(detail);
    row.expandable = expandable;
    row.show_body = showBody;
    row.show_who = row.kind != "user" && row.kind != "assistant" && row.kind != "compaction" &&
                   row.kind != "system";
    row.css_class = "msg-" + row.kind;
    return row;
}

std::string loginKindName(int kind) {
    switch (kind) {
        case 1:
            return "form";
        case 2:
            return "code";
        case 3:
            return "success";
        case 4:
            return "error";
        case 5:
            return "cancelled";
        case 6:
            return "expired";
        default:
            return "hidden";
    }
}

std::string formatTimestamp(std::int64_t epochMs) {
    if (epochMs <= 0) return "";
    const std::time_t seconds = static_cast<std::time_t>(epochMs / 1000);
    std::tm tm{};
#if defined(_WIN32)
    (void)localtime_s(&tm, &seconds);
#else
    (void)localtime_r(&seconds, &tm);
#endif
    char buffer[32] = {};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &tm) == 0) return "";
    return std::string(buffer);
}

std::string formatCost(std::int64_t micros) {
    if (micros <= 0) return "";
    const std::int64_t milli = (micros + 500) / 1000;
    char buffer[48] = {};
    (void)std::snprintf(buffer, sizeof(buffer), "$%lld.%03lld",
                        static_cast<long long>(milli / 1000), static_cast<long long>(milli % 1000));
    return std::string(buffer);
}

std::string exportFileName(const std::string &sessionId, const std::string &format,
                           std::int64_t nowMs) {
    std::string safe;
    for (const char ch : sessionId) {
        if (std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_' || ch == '-') {
            safe.push_back(ch);
        }
    }
    safe = safe.substr(0, 12);
    if (safe.empty()) safe = "session";
    const std::time_t seconds = static_cast<std::time_t>(nowMs / 1000);
    std::tm tm{};
#if defined(_WIN32)
    (void)gmtime_s(&tm, &seconds);
#else
    (void)gmtime_r(&seconds, &tm);
#endif
    char stamp[32] = {};
    (void)std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H-%M-%SZ", &tm);
    return "thinking-export-" + safe + "-" + std::string(stamp) +
           (format == "jsonl" ? ".jsonl" : ".md");
}

std::string contentToText(const Json &content) {
    if (content.isString()) return content.asString();
    if (!content.isArray()) return "";
    std::string out;
    for (const auto &raw : content.asArray()) {
        if (raw.isString()) {
            if (!out.empty()) out += "\n";
            out += raw.asString();
            continue;
        }
        if (!raw.isObject()) continue;
        const std::string type = stringField(raw, "type");
        if (type == "text") {
            const std::string text = stringField(raw, "text");
            if (text.empty()) continue;
            if (!out.empty()) out += "\n";
            out += text;
        } else if (type == "thinking") {
            const std::string text = stringField(raw, "thinking");
            if (text.empty()) continue;
            if (!out.empty()) out += "\n";
            out += text;
        } else if (type == "image") {
            const std::string mime = stringField(raw, "mimeType", "image");
            if (!out.empty()) out += "\n";
            out += "[image " + mime + "]";
        }
    }
    return out;
}

std::string messageContentText(const Json &body) {
    const Json *message = field(body, "message");
    if (message == nullptr || !message->isObject()) {
        const Json *content = field(body, "content");
        return content != nullptr ? contentToText(*content) : std::string();
    }
    const Json *content = field(*message, "content");
    return content != nullptr ? contentToText(*content) : std::string();
}

std::string toolResultText(const Json &body) {
    if (const Json *content = field(body, "content")) {
        return contentToText(*content);
    }
    if (const Json *details = field(body, "details")) {
        return thinking::kernel::canonical(*details);
    }
    return "";
}

std::string summarizeToolArgs(const std::string &name, const Json &args) {
    for (const char *key : {"path", "command", "pattern", "url", "task"}) {
        const std::string value = stringField(args, key);
        if (!value.empty()) {
            return value.size() > 84 ? truncateUtf8(value, 82) + "…" : value;
        }
    }
    const std::string compact = thinking::kernel::canonical(args);
    if (compact.empty() || compact == "{}") return name;
    return compact.size() > 84 ? truncateUtf8(compact, 82) + "…" : compact;
}

std::string joinParts(const std::vector<std::string> &parts, std::string_view sep) {
    std::string out;
    for (const auto &part : parts) {
        if (part.empty()) continue;
        if (!out.empty()) out += sep;
        out += part;
    }
    return out;
}

int parseSmallIndex(std::string_view text) {
    if (text.empty() || text.size() > 6) return 0;
    int value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return 0;
        value = value * 10 + (ch - '0');
    }
    return value;
}

}  // namespace

TuiApp::TuiApp() {
    view = kView;
    seedMockData();
    bindAll();
}

TuiApp::~TuiApp() { shutdown(); }

bool TuiApp::isReal() const { return backend_ != nullptr && backend_->running(); }

void TuiApp::shutdown() {
    ++poll_generation;
    poll_scheduled = false;
    if (backend_ != nullptr) {
        backend_->shutdown();
        backend_.reset();
    }
}

bool TuiApp::submitHost(const std::string &command, Json args, Json *result, std::string *error) {
    if (!isReal()) {
        if (error != nullptr) *error = "host not connected";
        return false;
    }
    auto output = backend_->submit(command, std::move(args), error);
    if (!output) return false;
    if (result != nullptr) *result = *output;
    return true;
}

bool TuiApp::submitHostAsync(const std::string &command, Json args) {
    if (!isReal()) return false;
    return backend_->submitAsync(command, std::move(args));
}

bool TuiApp::invokeAsync(const std::string &commandName, Json args) {
    if (!isReal()) return false;
    return submitHostAsync("invoke",
                           thinking::kernel::objectOf({{"session", Json(backend_->session_id)},
                                                       {"command", Json(commandName)},
                                                       {"args", std::move(args)}}));
}

void TuiApp::schedulePoll() {
    if (!isReal() || poll_scheduled) return;
    poll_scheduled = true;
    const int generation = poll_generation;
    rtxui::PostDelayedTask(
        [this, generation] {
            if (generation != poll_generation) return;
            poll_scheduled = false;
            if (!isReal()) return;
            pollHost();
        },
        std::chrono::milliseconds(33));
}

void TuiApp::pollHost() {
    if (!isReal()) return;
    bool refresh = false;
    bool scroll = false;
    for (const auto &event : backend_->pollEvents(128)) {
        const std::string type = stringField(event, "type");
        const bool stateChanged = backend_->applyEvent(event);
        if (stateChanged) refresh = true;
        if (type == "view.commit" || type == "live.patch" || type == "live.close") scroll = true;
        if (type == "error") refresh = true;
        handleHostEvent(event);
    }
    if (refresh) {
        refreshRealState();
        if (scroll) pending_scroll_bottom = true;
    } else if (show_inspect) {
        rebuildInspect();
    }
    schedulePoll();
}

void TuiApp::handleHostEvent(const Json &event) {
    const std::string type = stringField(event, "type");
    const std::string eventSession = stringField(event, "session");
    if (!eventSession.empty() && eventSession != backend_->session_id &&
        eventSession != backend_->subagent_session_id) {
        return;
    }
    if (type == "event") {
        const std::string name = stringField(event, "name");
        const Json *payload = field(event, "payload");
        const Json empty = Json::object();
        const Json &data = payload != nullptr ? *payload : empty;
        if (name == "login" && data.isObject()) {
            // 用户已关闭登录卡：忽略迟到的代码/成功/失败事件；运行中 token 过期仍提示重新登录。
            const std::string state = stringField(data, "state");
            if (login_visible || state == "expired") {
                applyLoginEvent(data);
                rebuildDerived();
            }
        } else if (name == "models" && data.isObject()) {
            loadModelsFromEvent(data);
        }
    } else if (type == "error") {
        const std::string code = stringField(event, "code", "error");
        const std::string message = stringField(event, "message");
        showToast(message.empty() ? code : code + ": " + message);
    }
}

bool TuiApp::start(const TuiLaunchOptions &options, std::string *error) {
    shutdown();
    closeAllDemos();
    backend_ = std::make_unique<TuiBackend>();
    if (!backend_->start(options, error)) {
        backend_.reset();
        return false;
    }
    launch_cwd_ = options.cwd;
    if (launch_cwd_.empty()) {
        std::error_code ec;
        const auto cwd = std::filesystem::current_path(ec);
        launch_cwd_ = ec ? "." : cwd.string();
    }
    launch_model_ = options.model;
    launch_provider_ = options.provider;

    chat_rows.clear();
    live_text.clear();
    live_thinking.clear();
    streaming = false;
    draft.clear();
    ++draft_epoch;
    queue_items.clear();
    gate_active = false;
    gate_tool.clear();
    gate_args.clear();
    gate_key.clear();
    has_failure = false;
    failure_text.clear();
    todo_rows.clear();
    task_rows.clear();
    model_items.clear();
    model_rows.clear();
    model_filter.clear();
    current_model_key.clear();
    session_items.clear();
    session_rows.clear();
    session_filter.clear();
    inspect_tasks.clear();
    inspect_docs.clear();
    inspect_recipe.clear();
    inspect_events.clear();
    subagent_rows.clear();
    subagent_title.clear();
    login_visible = false;
    login_kind = 0;
    login_selected = 0;
    login_api_key_open = false;
    login_api_key.clear();
    login_provider_id.clear();
    login_provider_label_value.clear();
    login_user_code.clear();
    login_uri.clear();
    login_account.clear();
    login_error.clear();
    login_copied = false;
    login_providers.clear();
    expanded_ids_.clear();
    expanded_subagent_ids_.clear();
    session_title = "New session";
    session_cwd = launch_cwd_;
    session_provider.clear();
    session_model.clear();
    model_catalog_loaded = false;
    model_catalog_error.clear();
    session_effort = "medium";
    context_label = "0";
    cache_label = "0%";
    cost_label.clear();
    run_status = "idle";

    std::string chosen;
    if (!options.session_id.empty()) {
        chosen = options.session_id;
    } else if (!options.new_session) {
        Json listed;
        if (!backend_->listSessions(&listed, error)) {
            backend_->shutdown();
            backend_.reset();
            return false;
        }
        std::int64_t newest = -1;
        if (const Json *sessions = field(listed, "sessions");
            sessions != nullptr && sessions->isArray()) {
            for (const auto &item : sessions->asArray()) {
                const std::string id = stringField(item, "sessionId");
                if (id.empty()) continue;
                const std::int64_t updated = intField(item, "updatedAt", 0);
                if (chosen.empty() || updated >= newest) {
                    chosen = id;
                    newest = updated;
                }
            }
        }
    }
    if (chosen.empty()) {
        if (!backend_->createSession(launch_cwd_, launch_model_, launch_provider_, &chosen,
                                     error)) {
            backend_->shutdown();
            backend_.reset();
            return false;
        }
    }
    if (!backend_->openSession(chosen, false, false, error)) {
        backend_->shutdown();
        backend_.reset();
        return false;
    }
    refreshRealState();
    requestCatalog();
    pending_scroll_bottom = true;
    // 若 Screen 已存在则兜底启动轮询；否则 Digest 首次渲染时启动（RTXUI 无 runner 时会丢弃任务）。
    const int generation = poll_generation;
    rtxui::PostTask([this, generation] {
        if (generation == poll_generation) schedulePoll();
    });
    return true;
}

void TuiApp::requestCatalog() {
    if (!isReal() || backend_->session_id.empty()) return;
    if (!invokeAsync("catalog")) showToast("模型目录请求失败：host 不可用");
}

std::string TuiApp::findSubagentSession() const {
    if (!isReal()) return "";
    for (const auto &task : backend_->tasks) {
        if (stringField(task, "name") != "subagent") continue;
        const Json *checkpoint = field(task, "checkpoint");
        if (checkpoint != nullptr && checkpoint->isObject()) {
            const Json *sub = field(*checkpoint, "subagent");
            if (sub != nullptr && sub->isObject()) {
                const std::string child = stringField(*sub, "childSessionId");
                if (!child.empty()) return child;
            }
            const std::string direct = stringField(*checkpoint, "childSessionId");
            if (!direct.empty()) return direct;
        }
        const Json *result = field(task, "result");
        if (result != nullptr && result->isObject()) {
            const std::string child = stringField(*result, "sessionId");
            if (!child.empty()) return child;
        }
    }
    const auto liveIt = backend_->docs.find("live");
    if (liveIt != backend_->docs.end()) {
        const Json *tools = field(liveIt->second, "tools");
        if (tools != nullptr && tools->isArray()) {
            for (const auto &tool : tools->asArray()) {
                const std::string child = stringField(tool, "childSession");
                if (!child.empty()) return child;
            }
        }
    }
    return "";
}

void TuiApp::openSessionById(const std::string &sessionId, std::string *error) {
    if (!backend_->openSession(sessionId, false, false, error)) return;
    expanded_ids_.clear();
    expanded_subagent_ids_.clear();
    show_subagent = false;
    subagent_rows.clear();
    subagent_title.clear();
    refreshRealState();
    requestCatalog();
    pending_scroll_bottom = true;
}

std::vector<ChatRow> TuiApp::buildRowsFromEntries(const std::vector<Json> &entries,
                                                  const std::set<std::string> &expanded) {
    std::vector<ChatRow> rows;
    const bool includeLive =
        isReal() && std::addressof(entries) == std::addressof(backend_->entries);
    auto findRow = [&rows](const std::string &id) -> std::size_t {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].id == id) return i;
        }
        return rows.size();
    };
    auto styleRow = [](ChatRow &row) {
        row.css_class = "msg-" + row.kind;
        row.show_who = row.kind == "tool" || row.kind == "tool_error" || row.kind == "thinking" ||
                       row.kind == "uncertain";
    };
    for (const auto &entry : entries) {
        const std::string kind = stringField(entry, "kind");
        const std::string id = stringField(entry, "id");
        const Json *bodyPtr = field(entry, "body");
        const Json emptyBody = Json::object();
        const Json &body = bodyPtr != nullptr && bodyPtr->isObject() ? *bodyPtr : emptyBody;
        if (kind == "user") {
            ChatRow row;
            row.id = id;
            row.kind = "user";
            row.body = messageContentText(body);
            row.show_body = true;
            row.expandable = false;
            styleRow(row);
            if (!row.body.empty()) rows.push_back(std::move(row));
            continue;
        }
        if (kind == "assistant") {
            const Json *message = field(body, "message");
            const Json *content = message != nullptr && message->isObject()
                                      ? field(*message, "content")
                                      : field(body, "content");
            if (content == nullptr) continue;
            if (content->isString()) {
                ChatRow row;
                row.id = id;
                row.kind = "assistant";
                row.body = content->asString();
                row.show_body = true;
                styleRow(row);
                if (!row.body.empty()) rows.push_back(std::move(row));
                continue;
            }
            if (!content->isArray()) continue;
            const auto &blocks = content->asArray();
            for (std::size_t index = 0; index < blocks.size(); ++index) {
                const Json &block = blocks[index];
                if (!block.isObject()) continue;
                const std::string type = stringField(block, "type");
                const std::string suffix = ":" + std::to_string(index);
                if (type == "text") {
                    const std::string text = stringField(block, "text");
                    if (text.empty()) continue;
                    ChatRow row;
                    row.id = id;
                    row.id += ":text";
                    row.id += suffix;
                    row.kind = "assistant";
                    row.body = text;
                    row.show_body = true;
                    styleRow(row);
                    rows.push_back(std::move(row));
                } else if (type == "thinking") {
                    const std::string thinking = stringField(block, "thinking");
                    if (thinking.empty()) continue;
                    ChatRow row;
                    row.id = id;
                    row.id += ":thinking";
                    row.id += suffix;
                    row.kind = "thinking";
                    row.who = "thinking";
                    row.detail = thinking;
                    row.show_body = false;
                    row.expandable = true;
                    row.expanded = expanded.contains(row.id);
                    styleRow(row);
                    rows.push_back(std::move(row));
                } else if (type == "redacted_thinking") {
                    ChatRow row;
                    row.id = id;
                    row.id += ":thinking";
                    row.id += suffix;
                    row.kind = "thinking";
                    row.who = "thinking";
                    row.detail = "[redacted thinking]";
                    row.show_body = false;
                    row.expandable = true;
                    row.expanded = expanded.contains(row.id);
                    styleRow(row);
                    rows.push_back(std::move(row));
                } else if (type == "tool_use") {
                    const std::string callId = stringField(block, "id");
                    const std::string name = stringField(block, "name", "tool");
                    const Json *inputPtr = field(block, "input");
                    const Json inputValue = inputPtr != nullptr ? *inputPtr : Json::object();
                    ChatRow row;
                    row.id = "tool:" + (callId.empty() ? id + suffix : callId);
                    row.kind = "tool";
                    row.who = name;
                    row.badge = "⚙";
                    row.meta = summarizeToolArgs(name, inputValue);
                    row.detail = thinking::kernel::canonical(inputValue);
                    if (includeLive && !callId.empty()) {
                        const auto it = backend_->live_targets.find("tools." + callId + ".output");
                        if (it != backend_->live_targets.end() && !it->second.empty()) {
                            row.detail += "\n── output ──\n" + it->second;
                        }
                    }
                    row.show_body = false;
                    row.expandable = true;
                    row.expanded = expanded.contains(row.id);
                    styleRow(row);
                    if (findRow(row.id) == rows.size()) rows.push_back(std::move(row));
                }
            }
            continue;
        }
        if (kind == "tool_result") {
            const std::string callId = stringField(body, "toolUseId");
            const std::string name = stringField(body, "name", "tool");
            const bool isError = boolField(body, "isError");
            const std::string output = toolResultText(body);
            const Json *details = field(body, "details");
            const bool uncertain =
                details != nullptr && details->isObject() && boolField(*details, "uncertain");
            const std::string rowId = "tool:" + callId;
            std::size_t index = callId.empty() ? rows.size() : findRow(rowId);
            if (uncertain) {
                ChatRow row;
                row.id = index < rows.size() ? rows[index].id : "toolresult:" + id;
                row.kind = "uncertain";
                row.who = "effect_uncertain";
                row.badge = "⚠";
                row.meta = details != nullptr ? stringField(*details, "key") : std::string();
                row.body = output;
                row.detail = thinking::kernel::canonical(*details);
                row.show_body = true;
                row.expandable = false;
                styleRow(row);
                if (index < rows.size())
                    rows[index] = std::move(row);
                else
                    rows.push_back(std::move(row));
                continue;
            }
            if (index < rows.size()) {
                ChatRow &row = rows[index];
                row.kind = isError ? "tool_error" : "tool";
                row.who = name;
                row.badge = isError ? "✗" : "✓";
                row.detail = output.empty() ? row.detail : output;
                row.expandable = true;
                row.expanded = expanded.contains(row.id);
                row.show_body = false;
                styleRow(row);
            } else {
                ChatRow row;
                row.id = "toolresult:" + id;
                row.kind = isError ? "tool_error" : "tool";
                row.who = name;
                row.badge = isError ? "✗" : "✓";
                row.meta = callId;
                row.detail = output;
                row.show_body = false;
                row.expandable = true;
                row.expanded = expanded.contains(row.id);
                styleRow(row);
                rows.push_back(std::move(row));
            }
            continue;
        }
        if (kind == "compaction") {
            ChatRow row;
            row.id = id;
            row.kind = "compaction";
            row.body = "── compressed ──";
            const std::string summary = stringField(body, "summary");
            if (!summary.empty()) row.body += "\n" + summary;
            row.show_body = true;
            styleRow(row);
            rows.push_back(std::move(row));
            continue;
        }
        if (kind == "context_edit") {
            ChatRow row;
            row.id = id;
            row.kind = "system";
            const std::string target = stringField(body, "target", "?");
            row.body = "[context edit → " + target + (boolField(body, "omit") ? " omit" : "") + "]";
            row.show_body = true;
            styleRow(row);
            rows.push_back(std::move(row));
            continue;
        }
        if (kind == "system" || kind == "reset") {
            ChatRow row;
            row.id = id;
            row.kind = "system";
            row.body = kind == "reset" ? "[reset]" : messageContentText(body);
            if (row.body.empty()) row.body = "[" + kind + "]";
            row.show_body = true;
            styleRow(row);
            rows.push_back(std::move(row));
            continue;
        }
        // usage / custom(event) 不进对话转录。
    }
    return rows;
}

void TuiApp::rebuildSubagentRows() {
    if (!isReal()) return;
    subagent_rows = buildRowsFromEntries(backend_->subagent_entries, expanded_subagent_ids_);
}

void TuiApp::rebuildInspect() {
    if (!isReal()) return;
    inspect_tasks.clear();
    std::size_t taskIndex = 0;
    for (const auto &task : backend_->tasks) {
        const std::string id = stringField(task, "id");
        const std::string name = stringField(task, "name");
        const std::string version = stringField(task, "version");
        const std::string status = stringField(task, "status");
        const std::string phase = stringField(task, "phase");
        std::string text = id;
        text += "  ";
        text += name;
        text += "@";
        text += version;
        text += "  ";
        text += status;
        if (!phase.empty()) text += "  phase=" + phase;
        const Json *waiting = field(task, "waitingOn");
        if (waiting != nullptr && waiting->isArray() && !waiting->asArray().empty()) {
            std::vector<std::string> tokens;
            for (const auto &token : waiting->asArray()) {
                if (token.isString()) tokens.push_back(token.asString());
            }
            text += "  waitingOn=" + joinParts(tokens, ",");
        }
        const std::string owner = stringField(task, "owner");
        if (!owner.empty()) text += "  owner=" + owner;
        const std::int64_t attempt = intField(task, "attempt", 0);
        if (attempt > 0) text += "  attempt=" + std::to_string(attempt);
        std::string cls = "inspect-dim";
        if (status == "running") {
            cls = "inspect-ok";
        } else if (status == "waiting" || status == "sleeping" || status == "pending") {
            cls = "inspect-warn";
        } else if (status == "failed") {
            cls = "inspect-error";
        }
        inspect_tasks.push_back(InspectListItem{"it-" + std::to_string(++taskIndex), text, cls});
    }

    inspect_docs.clear();
    std::size_t docIndex = 0;
    for (const auto &[name, value] : backend_->docs) {
        std::string summary;
        if (name == "live" && value.isObject()) {
            summary = "status=" + stringField(value, "status", "?");
            const std::string failure = stringField(value, "runFailure");
            if (!failure.empty()) summary += " runFailure=" + failure;
            if (const Json *gate = field(value, "pendingGate");
                gate != nullptr && gate->isObject()) {
                summary += " pendingGate=" + stringField(*gate, "key");
            }
            if (const Json *tools = field(value, "tools"); tools != nullptr && tools->isArray()) {
                summary += " tools=" + std::to_string(tools->asArray().size());
            }
        } else if (name == "inbox" && value.isArray()) {
            std::size_t queued = 0;
            for (const auto &item : value.asArray()) {
                if (stringField(item, "state") == "queued") ++queued;
            }
            summary = std::to_string(value.asArray().size()) + " items (" + std::to_string(queued) +
                      " queued)";
        } else if (name == "approvals" && value.isObject()) {
            summary = std::to_string(value.asObject().size()) + " decisions";
        } else if (name == "prompt" && value.isObject()) {
            const Json *sections = field(value, "sections");
            const Json *tools = field(value, "tools");
            const Json *missing = field(value, "missing");
            summary =
                "recipeId=" + stringField(value, "recipeId") + " sections=" +
                std::to_string(
                    sections != nullptr && sections->isArray() ? sections->asArray().size() : 0) +
                " tools=" +
                std::to_string(tools != nullptr && tools->isArray() ? tools->asArray().size() : 0) +
                " missing=" +
                std::to_string(missing != nullptr && missing->isArray() ? missing->asArray().size()
                                                                        : 0);
        } else if (name == "textfile" && value.isObject()) {
            std::vector<std::string> keys;
            for (const auto &[key, ignored] : value.asObject()) {
                (void)ignored;
                keys.push_back(key);
            }
            summary = std::to_string(keys.size()) + " files: " + joinParts(keys, ", ");
        } else {
            summary = truncateUtf8(thinking::kernel::canonical(value), 120);
        }
        std::string itemId = "id-";
        itemId += std::to_string(++docIndex);
        std::string text = "  ";
        text += name;
        text += "  ";
        text += summary;
        inspect_docs.emplace_back(
            InspectListItem{std::move(itemId), std::move(text), "inspect-dim"});
    }

    inspect_recipe.clear();
    std::size_t recipeIndex = 0;
    const auto promptIt = backend_->docs.find("prompt");
    if (promptIt != backend_->docs.end() && promptIt->second.isObject()) {
        const Json &prompt = promptIt->second;
        inspect_recipe.push_back(InspectListItem{"ir-" + std::to_string(++recipeIndex),
                                                 "recipe " + stringField(prompt, "recipeId") +
                                                     "  model=" + stringField(prompt, "model") +
                                                     "  effort=" + stringField(prompt, "effort"),
                                                 "inspect-dim"});
        if (const Json *sections = field(prompt, "sections");
            sections != nullptr && sections->isArray()) {
            for (const auto &section : sections->asArray()) {
                inspect_recipe.push_back(
                    InspectListItem{"ir-" + std::to_string(++recipeIndex),
                                    "  section " + stringField(section, "name") +
                                        " hash=" + truncateUtf8(stringField(section, "hash"), 12),
                                    "inspect-dim"});
            }
        }
        if (const Json *tools = field(prompt, "tools"); tools != nullptr && tools->isArray()) {
            std::vector<std::string> names;
            for (const auto &tool : tools->asArray()) names.push_back(stringField(tool, "name"));
            inspect_recipe.push_back(InspectListItem{
                "ir-" + std::to_string(++recipeIndex),
                "  tools(" + std::to_string(names.size()) + "): " + joinParts(names, ", "),
                "inspect-dim"});
        }
        if (const Json *missing = field(prompt, "missing");
            missing != nullptr && missing->isArray() && !missing->asArray().empty()) {
            std::vector<std::string> names;
            for (const auto &item : missing->asArray()) {
                names.push_back(item.isString()
                                    ? item.asString()
                                    : truncateUtf8(thinking::kernel::canonical(item), 32));
            }
            inspect_recipe.push_back(InspectListItem{"ir-" + std::to_string(++recipeIndex),
                                                     "  missing: " + joinParts(names, ", "),
                                                     "inspect-warn"});
        }
    }
    if (inspect_recipe.empty()) {
        inspect_recipe.push_back(
            InspectListItem{"ir-0", "（尚无 prompt/recipe 文档）", "inspect-dim"});
    }

    inspect_events.clear();
    std::size_t eventIndex = 0;
    const std::size_t start =
        backend_->recent_events.size() > 12 ? backend_->recent_events.size() - 12 : 0;
    for (std::size_t i = start; i < backend_->recent_events.size(); ++i) {
        inspect_events.push_back(InspectListItem{"ie-" + std::to_string(++eventIndex),
                                                 backend_->recent_events[i], "inspect-dim"});
    }
    if (inspect_events.empty()) {
        inspect_events.push_back(InspectListItem{"ie-0", "（尚无事件）", "inspect-dim"});
    }
}

void TuiApp::refreshRealState() {
    if (!isReal()) return;
    const auto doc = [this](std::string_view name) -> const Json * {
        const auto it = backend_->docs.find(std::string(name));
        return it == backend_->docs.end() ? nullptr : &it->second;
    };
    const Json *meta = doc("meta");
    const Json *agent = doc("agent");
    const Json *usage = doc("usage");
    const Json *live = doc("live");

    session_title = meta != nullptr ? stringField(*meta, "title", "New session") : "New session";
    session_cwd = meta != nullptr ? stringField(*meta, "cwd", launch_cwd_) : launch_cwd_;
    session_provider = agent != nullptr ? stringField(*agent, "provider") : std::string();
    session_model = agent != nullptr ? stringField(*agent, "model") : std::string();
    session_effort = agent != nullptr ? stringField(*agent, "effort", "medium") : "medium";
    current_model_key = session_model;
    if (!session_model.empty() && !session_provider.empty() &&
        !session_model.starts_with(session_provider + "/")) {
        current_model_key = session_provider + "/" + session_model;
    }

    std::int64_t contextTokens = 0;
    std::int64_t cacheRead = 0;
    std::int64_t input = 0;
    std::int64_t cacheWrite = 0;
    std::string costText;
    if (usage != nullptr && usage->isObject()) {
        contextTokens = intField(*usage, "contextTokens", 0);
        input = intField(*usage, "input", 0);
        cacheRead = intField(*usage, "cacheRead", 0);
        cacheWrite = intField(*usage, "cacheWrite", 0);
        const std::int64_t output = intField(*usage, "output", 0);
        if (contextTokens <= 0) contextTokens = input + output;
        costText = formatCost(intField(*usage, "costMicros", 0));
    }
    if (live != nullptr && live->isObject()) {
        const std::int64_t liveContext = intField(*live, "contextTokens", 0);
        if (liveContext > 0) contextTokens = liveContext;
    }
    std::int64_t contextWindow = 0;
    for (const auto &item : model_items) {
        if (item.route_key == current_model_key && item.context_window > 0) {
            contextWindow = item.context_window;
            break;
        }
    }
    if (contextWindow <= 0 && agent != nullptr) {
        contextWindow = intField(*agent, "contextWindow", 0);
    }
    context_label =
        formatTokens(static_cast<std::uint64_t>(std::max<std::int64_t>(0, contextTokens)));
    if (contextWindow > 0) {
        context_label += " / " + formatTokens(static_cast<std::uint64_t>(contextWindow));
    }
    const std::int64_t cacheTotal = cacheRead + input + cacheWrite;
    cache_label =
        cacheTotal > 0
            ? std::to_string(static_cast<std::int64_t>(std::llround(
                  static_cast<double>(cacheRead) * 100.0 / static_cast<double>(cacheTotal)))) +
                  "%"
            : "0%";
    cost_label = std::move(costText);

    const std::string liveStatus = live != nullptr ? stringField(*live, "status") : std::string();
    gate_active = false;
    gate_tool.clear();
    gate_args.clear();
    gate_key.clear();
    if (live != nullptr) {
        const Json *gate = field(*live, "pendingGate");
        if (gate != nullptr && gate->isObject()) {
            gate_key = stringField(*gate, "key");
            if (!gate_key.empty()) {
                gate_active = true;
                gate_tool = stringField(*gate, "tool", "tool");
                const Json *args = field(*gate, "args");
                gate_args = args != nullptr ? thinking::kernel::canonical(*args) : std::string();
            }
        }
    }
    has_failure = false;
    failure_text.clear();
    if (live != nullptr) {
        const std::string runFailure = stringField(*live, "runFailure");
        if (!runFailure.empty()) {
            has_failure = true;
            failure_text = runFailure;
            if (const Json *resilience = field(*live, "resilience");
                resilience != nullptr && resilience->isObject()) {
                const std::string lastError = stringField(*resilience, "lastError");
                if (!lastError.empty()) failure_text += " · " + truncateUtf8(lastError, 200);
            }
            if (runFailure == "no_model") failure_text += "（/login 登录后 /model 选择模型）";
        }
    }

    const bool busy = backend_->wake_active || liveStatus == "running" || liveStatus == "waiting";
    if (busy) {
        run_status = (liveStatus == "waiting" || gate_active) ? "waiting" : "running";
    } else {
        run_status = "idle";
    }
    streaming = busy && !gate_active;

    std::vector<std::pair<int, std::string>> textParts;
    std::vector<std::pair<int, std::string>> thinkingParts;
    for (const auto &[target, content] : backend_->live_targets) {
        if (!target.starts_with("partial:")) continue;
        const bool isText = target.ends_with(".text");
        const bool isThinking = target.ends_with(".thinking");
        if (!isText && !isThinking) continue;
        const std::size_t dot = target.rfind('.');
        if (dot == std::string::npos) continue;
        const std::size_t prevDot = target.rfind('.', dot - 1);
        const std::string indexText = prevDot == std::string::npos
                                          ? std::string()
                                          : target.substr(prevDot + 1, dot - prevDot - 1);
        const int index = parseSmallIndex(indexText);
        if (isText)
            textParts.emplace_back(index, content);
        else
            thinkingParts.emplace_back(index, content);
    }
    std::ranges::sort(textParts, [](const auto &a, const auto &b) { return a.first < b.first; });
    std::ranges::sort(thinkingParts,
                      [](const auto &a, const auto &b) { return a.first < b.first; });
    live_text.clear();
    for (const auto &[index, content] : textParts) {
        (void)index;
        live_text += content;
    }
    live_thinking.clear();
    for (const auto &[index, content] : thinkingParts) {
        (void)index;
        live_thinking += content;
    }

    queue_items.clear();
    if (const Json *inbox = doc("inbox"); inbox != nullptr && inbox->isArray()) {
        for (const auto &item : inbox->asArray()) {
            if (stringField(item, "state") != "queued") continue;
            QueueItem row;
            row.id = stringField(item, "id");
            row.kind = stringField(item, "kind", "prompt");
            row.content = stringField(item, "content");
            row.css_class = "queue-" + row.kind;
            queue_items.push_back(std::move(row));
        }
    }

    todo_rows.clear();
    if (const Json *todo = doc("todo"); todo != nullptr && todo->isObject()) {
        std::size_t todoIndex = 0;
        auto appendTodo = [this, &todoIndex](const Json &item) {
            const std::string status = stringField(item, "status", "pending");
            TodoRow row;
            row.id = stringField(item, "id", "todo-" + std::to_string(++todoIndex));
            row.title = stringField(item, "title");
            row.status = status;
            if (status == "done") {
                row.glyph = "☑";
                row.css_class = "todo-done";
            } else if (status == "in_progress") {
                row.glyph = "◐";
                row.css_class = "todo-active";
            } else {
                row.glyph = "☐";
                row.css_class = "todo-pending";
            }
            if (!row.title.empty()) todo_rows.push_back(std::move(row));
        };
        if (const Json *loose = field(*todo, "todos"); loose != nullptr && loose->isArray()) {
            for (const auto &item : loose->asArray()) appendTodo(item);
        }
        if (const Json *groups = field(*todo, "groups"); groups != nullptr && groups->isArray()) {
            for (const auto &group : groups->asArray()) {
                if (const Json *items = field(group, "todos");
                    items != nullptr && items->isArray()) {
                    for (const auto &item : items->asArray()) appendTodo(item);
                }
            }
        }
    }

    task_rows.clear();
    std::vector<TaskRow> activeRows;
    std::vector<TaskRow> finishedRows;
    for (const auto &task : backend_->tasks) {
        const std::string id = stringField(task, "id");
        const std::string name = stringField(task, "name");
        const std::string version = stringField(task, "version");
        const std::string status = stringField(task, "status", "pending");
        const std::string phase = stringField(task, "phase");
        TaskRow row;
        row.id = id;
        row.label = name;
        row.label += "@";
        row.label += version;
        if (!phase.empty() && status != "done" && status != "failed") row.label += " · " + phase;
        row.status = status;
        if (status == "running") {
            row.css_class = "task-running";
        } else if (status == "waiting" || status == "sleeping" || status == "pending") {
            row.css_class = "task-waiting";
        } else if (status == "done") {
            row.css_class = "task-done";
        } else {
            row.css_class = "task-failed";
        }
        if (status == "done" || status == "failed") {
            finishedRows.push_back(std::move(row));
        } else {
            activeRows.push_back(std::move(row));
        }
    }
    if (!activeRows.empty()) {
        for (std::size_t i = 0; i < activeRows.size() && i < 6; ++i) {
            task_rows.push_back(std::move(activeRows[i]));
        }
    } else {
        const std::size_t start = finishedRows.size() > 4 ? finishedRows.size() - 4 : 0;
        for (std::size_t i = start; i < finishedRows.size(); ++i) {
            task_rows.push_back(std::move(finishedRows[i]));
        }
    }

    chat_rows = buildRowsFromEntries(backend_->entries, expanded_ids_);
    if (show_subagent || !backend_->subagent_session_id.empty()) rebuildSubagentRows();
    rebuildInspect();
    rebuildDerived();
}

void TuiApp::loadModelsFromEvent(const Json &payload) {
    const bool ok = boolField(payload, "ok", true);
    model_catalog_loaded = true;
    if (!ok) {
        model_catalog_error = stringField(payload, "error", "unknown");
        showToast("模型目录刷新失败：" + model_catalog_error);
    } else {
        model_catalog_error.clear();
    }
    const Json *items = field(payload, "items");
    if (items == nullptr || !items->isArray()) return;
    std::vector<ModelItem> parsed;
    for (const auto &raw : items->asArray()) {
        if (!raw.isObject()) continue;
        const std::string provider = stringField(raw, "provider");
        const std::string id = stringField(raw, "id");
        if (id.empty()) continue;
        const std::string name = stringField(raw, "name", id);
        const std::string providerName = stringField(raw, "providerName", provider);
        const std::int64_t contextWindow = intField(raw, "contextWindow", 0);
        ModelItem item;
        item.id = id;
        item.provider = provider;
        item.provider_name = providerName;
        item.name = name;
        item.route_key = id;
        if (!provider.empty()) {
            item.route_key = provider;
            item.route_key += "/";
            item.route_key += id;
        }
        item.context_window = contextWindow;
        item.reasoning = boolField(raw, "reasoning");
        const Json *meta = field(raw, "meta");
        item.free = meta != nullptr && meta->isObject() && boolField(*meta, "free");
        item.has_key = boolField(raw, "hasKey");
        item.current = boolField(raw, "current");
        item.context_label = contextWindow > 0
                                 ? formatTokens(static_cast<std::uint64_t>(contextWindow))
                                 : std::string();
        std::vector<std::string> tags;
        if (!item.context_label.empty()) tags.push_back(item.context_label);
        if (item.reasoning) tags.emplace_back("思考");
        if (item.free) tags.emplace_back("免费");
        if (!item.has_key && !item.free) tags.emplace_back("无凭证");
        if (const Json *input = field(raw, "input"); input != nullptr && input->isArray()) {
            for (const auto &entry : input->asArray()) {
                if (entry.isString() && entry.asString() == "image") tags.emplace_back("图像");
            }
        }
        item.meta = joinParts(tags, " / ");
        parsed.push_back(std::move(item));
    }
    model_items = std::move(parsed);
    if (current_model_key.empty()) {
        for (const auto &item : model_items) {
            if (item.current) {
                current_model_key = item.route_key;
                break;
            }
        }
    }
    if (std::cmp_greater_equal(model_selected, model_items.size())) model_selected = 0;
    refreshRealState();
}

void TuiApp::refreshLoginProviders() {
    const std::string selectedId = login_provider_id;
    for (auto &row : login_providers) {
        row.css_class = row.id == selectedId ? "pick-selected" : "";
    }
    if (login_provider_id.empty() && !login_providers.empty()) {
        login_provider_id = login_providers.front().id;
        login_provider_label_value = login_providers.front().label;
    }
}

void TuiApp::refreshLoginFormState() {
    if (login_providers.empty()) {
        login_provider_id.clear();
        login_provider_label_value.clear();
        return;
    }
    int found = -1;
    for (std::size_t i = 0; i < login_providers.size(); ++i) {
        if (login_providers[i].id == login_provider_id) {
            found = static_cast<int>(i);
            break;
        }
    }
    if (found < 0) {
        found = 0;
        login_provider_id = login_providers.front().id;
        login_provider_label_value = login_providers.front().label;
    }
    login_selected = found;
    refreshLoginProviders();
}

void TuiApp::applyLoginEvent(const Json &payload) {
    const std::string state = stringField(payload, "state");
    if (state == "form") {
        login_visible = true;
        login_kind = 1;
        login_error.clear();
        login_copied = false;
        login_api_key_open = false;
        login_providers.clear();
        if (const Json *providers = field(payload, "providers");
            providers != nullptr && providers->isArray()) {
            for (const auto &raw : providers->asArray()) {
                if (!raw.isObject()) continue;
                LoginProviderRow row;
                row.id = stringField(raw, "id");
                if (row.id.empty()) continue;
                row.label = stringField(raw, "label", row.id);
                const bool authed = boolField(raw, "authed");
                if (!authed) {
                    row.status = "未登录";
                } else {
                    std::vector<std::string> details;
                    const std::string email = stringField(raw, "email");
                    const std::string orgName = stringField(raw, "orgName");
                    if (!email.empty()) details.push_back(email);
                    if (!orgName.empty()) details.push_back(orgName);
                    row.status =
                        details.empty() ? "已登录" : "已登录（" + joinParts(details, " @ ") + "）";
                }
                login_providers.push_back(std::move(row));
            }
        }
        login_provider_id.clear();
        const std::string preferred = stringField(payload, "provider");
        if (!preferred.empty()) login_provider_id = preferred;
        refreshLoginFormState();
        return;
    }
    if (state == "code") {
        login_visible = true;
        login_kind = 2;
        login_api_key_open = false;
        login_api_key.clear();
        login_copied = false;
        login_provider_id = stringField(payload, "provider");
        for (const auto &row : login_providers) {
            if (row.id == login_provider_id) login_provider_label_value = row.label;
        }
        if (login_provider_label_value.empty()) login_provider_label_value = login_provider_id;
        login_user_code = stringField(payload, "userCode");
        login_uri = stringField(payload, "verificationUri");
        return;
    }
    if (state == "success") {
        login_visible = true;
        login_kind = 3;
        login_api_key_open = false;
        login_api_key.clear();
        login_provider_id = stringField(payload, "provider");
        for (const auto &row : login_providers) {
            if (row.id == login_provider_id) login_provider_label_value = row.label;
        }
        if (login_provider_label_value.empty()) login_provider_label_value = login_provider_id;
        std::vector<std::string> parts;
        const std::string email = stringField(payload, "email");
        const std::string orgName = stringField(payload, "orgName");
        if (!email.empty()) parts.push_back(email);
        if (!orgName.empty()) parts.push_back(orgName);
        login_account = joinParts(parts, " @ ");
        login_error.clear();
        return;
    }
    if (state == "error") {
        login_visible = true;
        login_kind = 4;
        login_api_key_open = false;
        login_provider_id = stringField(payload, "provider");
        for (const auto &row : login_providers) {
            if (row.id == login_provider_id) login_provider_label_value = row.label;
        }
        if (login_provider_label_value.empty()) login_provider_label_value = login_provider_id;
        login_error = stringField(payload, "error", "login_failed");
        return;
    }
    if (state == "cancelled") {
        if (!login_visible) return;
        login_kind = 5;
        login_provider_id = stringField(payload, "provider");
        for (const auto &row : login_providers) {
            if (row.id == login_provider_id) login_provider_label_value = row.label;
        }
        return;
    }
    if (state == "expired") {
        login_visible = true;
        login_kind = 6;
        login_provider_id = stringField(payload, "provider");
        for (const auto &row : login_providers) {
            if (row.id == login_provider_id) login_provider_label_value = row.label;
        }
    }
}

void TuiApp::executeSlashReal(const std::string &name, const std::string &arg) {
    if (!isReal()) return;
    if (name == "model") {
        if (arg.empty()) {
            OpenModels();
            return;
        }
        for (const auto &item : model_items) {
            if (item.route_key == arg) {
                const std::string provider = item.provider;
                const std::string routeKey = item.route_key;
                std::string error;
                if (!submitHost("setModel",
                                thinking::kernel::objectOf({{"session", Json(backend_->session_id)},
                                                            {"provider", Json(provider)},
                                                            {"model", Json(routeKey)}}),
                                nullptr, &error)) {
                    showToast("设置模型失败：" + error);
                    return;
                }
                current_model_key = routeKey;
                session_provider = provider;
                session_model = routeKey;
                showToast("已设置模型：" + item.name);
                return;
            }
        }
        const std::string lower = toLower(arg);
        for (const auto &item : model_items) {
            if (toLower(item.id) == lower || toLower(item.name) == lower) {
                const std::string provider = item.provider;
                const std::string routeKey = item.route_key;
                std::string error;
                if (!submitHost("setModel",
                                thinking::kernel::objectOf({{"session", Json(backend_->session_id)},
                                                            {"provider", Json(provider)},
                                                            {"model", Json(routeKey)}}),
                                nullptr, &error)) {
                    showToast("设置模型失败：" + error);
                    return;
                }
                current_model_key = routeKey;
                session_provider = provider;
                session_model = routeKey;
                showToast("已设置模型：" + item.name);
                return;
            }
        }
        model_filter = arg;
        model_selected = 0;
        show_model_picker = true;
        if (model_items.empty()) requestCatalog();
        rebuildDerived();
        return;
    }
    auto requireSession = [this]() -> bool {
        if (!backend_->session_id.empty()) return true;
        showToast("没有打开的会话");
        return false;
    };
    if (!requireSession()) return;
    if (name == "effort") {
        if (arg != "off" && arg != "low" && arg != "medium" && arg != "high" && arg != "max") {
            showToast("用法：/effort off|low|medium|high|max");
            return;
        }
        std::string error;
        if (!submitHost("setEffort",
                        thinking::kernel::objectOf(
                            {{"session", Json(backend_->session_id)}, {"effort", Json(arg)}}),
                        nullptr, &error)) {
            showToast("设置 effort 失败：" + error);
            return;
        }
        showToast("effort 已设置为 " + arg);
        return;
    }
    if (name == "access") {
        if (arg != "full" && arg != "sandbox") {
            showToast("用法：/access full|sandbox");
            return;
        }
        std::string error;
        if (!submitHost("setAccess",
                        thinking::kernel::objectOf(
                            {{"session", Json(backend_->session_id)}, {"accessMode", Json(arg)}}),
                        nullptr, &error)) {
            showToast("设置 access 失败：" + error);
            return;
        }
        showToast("accessMode 已设置为 " + arg);
        return;
    }
    if (name == "approval") {
        if (arg != "auto" && arg != "ask") {
            showToast("用法：/approval auto|ask");
            return;
        }
        std::string error;
        if (!submitHost("setAccess",
                        thinking::kernel::objectOf(
                            {{"session", Json(backend_->session_id)}, {"approvalMode", Json(arg)}}),
                        nullptr, &error)) {
            showToast("设置 approval 失败：" + error);
            return;
        }
        showToast("approvalMode 已设置为 " + arg);
        return;
    }
    if (name == "compact") {
        Json::Object args{{"session", Json(backend_->session_id)}};
        if (!arg.empty()) args.emplace("instructions", Json(arg));
        std::string error;
        if (!submitHost("compact", Json(std::move(args)), nullptr, &error)) {
            showToast("压缩失败：" + error);
            return;
        }
        showToast("已请求压缩上下文");
        return;
    }
    if (name == "fork") {
        Json::Object args{{"session", Json(backend_->session_id)}};
        if (!arg.empty()) args.emplace("atEntryId", Json(arg));
        Json result;
        std::string error;
        if (!submitHost("fork", Json(std::move(args)), &result, &error)) {
            showToast("fork 失败：" + error);
            return;
        }
        const std::string forked = stringField(result, "sessionId");
        if (forked.empty()) {
            showToast("fork 失败：返回空 sessionId");
            return;
        }
        if (!backend_->openSession(forked, false, false, &error)) {
            showToast("打开 fork 会话失败：" + error);
            return;
        }
        expanded_ids_.clear();
        refreshRealState();
        requestCatalog();
        pending_scroll_bottom = true;
        showToast("已 fork 并打开新会话：" + forked);
        return;
    }
    if (name == "rename") {
        if (arg.empty()) {
            showToast("用法：/rename <title>");
            return;
        }
        std::string error;
        if (!submitHost("rename",
                        thinking::kernel::objectOf(
                            {{"session", Json(backend_->session_id)}, {"title", Json(arg)}}),
                        nullptr, &error)) {
            showToast("重命名失败：" + error);
            return;
        }
        session_title = arg;
        showToast("会话已重命名为：" + arg);
        return;
    }
    if (name == "export") {
        if (!arg.empty() && arg != "md" && arg != "markdown" && arg != "jsonl") {
            showToast("用法：/export [md|jsonl]");
            return;
        }
        const std::string format = arg == "jsonl" ? "jsonl" : "markdown";
        Json result;
        std::string error;
        if (!submitHost("export",
                        thinking::kernel::objectOf(
                            {{"session", Json(backend_->session_id)}, {"format", Json(format)}}),
                        &result, &error)) {
            showToast("导出失败：" + error);
            return;
        }
        const std::string content = stringField(result, "content");
        const std::int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
        const std::string filename = exportFileName(backend_->session_id, format, nowMs);
        const std::string &exportDir = session_cwd.empty() ? launch_cwd_ : session_cwd;
        const std::filesystem::path target =
            std::filesystem::path(exportDir.empty() ? "." : exportDir) / filename;
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) {
            showToast("导出写入失败：" + target.string());
            return;
        }
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            showToast("导出写入失败：" + target.string());
            return;
        }
        showToast("已导出：" + target.string());
        return;
    }
    if (name == "login") {
        OpenLogin();
        return;
    }
    if (name == "new") {
        NewMockSession();
        return;
    }
    if (name == "sessions") {
        OpenSessions();
        return;
    }
    if (name == "inspect") {
        OpenInspect();
        return;
    }
    if (name == "help") {
        OpenHelp();
        return;
    }
    if (name == "sidebar") {
        ToggleSidebar();
        return;
    }
    if (name == "quit" || name == "exit") {
        if (on_quit) on_quit();
        return;
    }
    showToast("未知命令：/" + name);
}

void TuiApp::LoadEarlier() {
    if (!isReal()) return;
    if (!backend_->has_before) return;
    std::string error;
    if (!backend_->loadEarlier(&error)) {
        showToast("加载更早失败：" + error);
        return;
    }
    refreshRealState();
    pending_scroll_bottom = false;
}

void TuiApp::ToggleSubagentRow(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= subagent_rows.size()) return;
    ChatRow &row = subagent_rows[static_cast<std::size_t>(index)];
    if (!row.expandable) return;
    row.expanded = !row.expanded;
    if (row.expanded)
        expanded_subagent_ids_.insert(row.id);
    else
        expanded_subagent_ids_.erase(row.id);
}

void TuiApp::bindAll() {
    Bind(session_title);
    Bind(session_cwd);
    Bind(session_provider);
    Bind(session_model);
    Bind(session_effort);
    Bind(context_label);
    Bind(cache_label);
    Bind(cost_label);
    Bind(run_status);

    Bind(chat_rows);
    Bind(live_text);
    Bind(live_thinking);
    Bind(streaming);
    Bind(liveVisible);
    Bind(hasLiveThinking);
    Bind(emptyConversation);

    Bind(sidebar_open);
    Bind(todo_rows);
    Bind(task_rows);

    Bind(draft);
    Bind(draft_epoch);
    Bind(queue_items);
    Bind(hasQueue);
    Bind(slash_rows);
    Bind(hasSlashRows);
    Bind(gate_active);
    Bind(gate_tool);
    Bind(gate_args);
    Bind(gate_key);
    Bind(has_failure);
    Bind(hasRunFailure);
    Bind(failurePanelClass);
    Bind(queuePanelClass);
    Bind(gatePanelClass);
    Bind(slashPanelClass);
    Bind(failure_text);
    Bind(composerActive);
    Bind(composerDisabledText);
    Bind(composerHint);
    Bind(statusClass);

    Bind(show_help);
    Bind(show_model_picker);
    Bind(show_sessions);
    Bind(show_palette);
    Bind(show_inspect);
    Bind(show_subagent);

    Bind(model_rows);
    Bind(model_filter);
    Bind(modelCountLabel);
    Bind(modelStatusText);
    Bind(loadEarlierClass);
    Bind(sidebarFooterText);
    Bind(session_rows);
    Bind(session_filter);
    Bind(command_rows);
    Bind(command_filter);
    Bind(inspect_tab);
    Bind(inspect_tasks);
    Bind(inspect_docs);
    Bind(inspect_recipe);
    Bind(inspect_events);
    Bind(inspectTabTasksClass);
    Bind(inspectTabDocsClass);
    Bind(inspectTabRecipeClass);
    Bind(inspectTabEventsClass);
    Bind(inspectTabTasks);
    Bind(inspectTabDocs);
    Bind(inspectTabRecipe);
    Bind(inspectTabEvents);

    Bind(subagent_rows);
    Bind(subagent_title);
    Bind(help_items);

    Bind(login_visible);
    Bind(login_kind);
    Bind(login_selected);
    Bind(login_copied);
    Bind(login_api_key_open);
    Bind(login_api_key);
    Bind(login_provider_id);
    Bind(login_provider_label_value);
    Bind(login_user_code);
    Bind(login_uri);
    Bind(login_account);
    Bind(login_error);
    Bind(login_providers);
    Bind(loginTitle);
    Bind(loginIsForm);
    Bind(loginIsCode);
    Bind(loginIsSuccess);
    Bind(loginIsError);
    Bind(loginIsCancelled);
    Bind(loginIsExpired);
    Bind(loginProviderLabel);
    Bind(loginCodeHint);

    Bind(show_toast);
    Bind(toast_message);

    Bind(ToggleSidebar);
    Bind(OpenHelp);
    Bind(CloseHelp);
    Bind(OpenSessions);
    Bind(CloseSessions);
    Bind(OpenPalette);
    Bind(ClosePalette);
    Bind(OpenModels);
    Bind(CloseModels);
    Bind(OpenInspect);
    Bind(CloseInspect);
    Bind(SetInspectTab);
    Bind(OpenSubagent);
    Bind(CloseSubagent);
    Bind(OpenLogin);
    Bind(CloseLogin);

    Bind(ToggleRow);
    Bind(RetryUncertain);
    Bind(SkipUncertain);
    Bind(ToggleTodo);

    Bind(SubmitComposer);
    Bind(AbortRun);
    Bind(ApproveGate);
    Bind(DenyGate);

    Bind(PickModel);
    Bind(RefreshModels);
    Bind(ApplyModelFilter);
    Bind(OpenSession);
    Bind(NewMockSession);
    Bind(RunPaletteCommand);
    Bind(CompleteSlash);

    Bind(LoginPickProvider);
    Bind(LoginStartSelected);
    Bind(LoginToggleApiKey);
    Bind(LoginRefreshForm);
    Bind(LoginSubmitApiKey);
    Bind(LoginCancelApiKey);
    Bind(LoginCopyCode);
    Bind(LoginOpenUri);
    Bind(LoginCancel);
    Bind(LoginRetry);
    Bind(LoadEarlier);
    Bind(ToggleSubagentRow);
}

void TuiApp::seedMockData() {
    session_title = "Add retry handling to fetch client";
    session_cwd = "~/projects/demo/fetch-client";
    session_provider = "opencode-go";
    session_model = "glm-5.2";
    session_effort = "high";
    context_label = "42.3k / 128k";
    cache_label = "86%";
    cost_label = "$0.018";
    run_status = "idle";
    current_model_key = "opencode-go/glm-5.2";

    chat_rows.push_back(makeRow("m-1", "user", "you",
                                "Add retry handling to the fetch client and update the tests."));
    chat_rows.push_back(makeRow("m-2", "assistant", "assistant",
                                "I'll start by reviewing the fetch client and its test suite."));
    {
        ChatRow thinking = makeRow(
            "m-3", "thinking", "thinking", "", {}, "1.4s",
            "The client uses a single fetch call with no retry path. Tests mock fetch with a\n"
            "mock server, so I can add backoff coverage without network access.",
            true, false);
        chat_rows.push_back(std::move(thinking));
    }
    {
        ChatRow read1 =
            makeRow("m-4", "tool", "Read", "", "⚙", "src/api/client.ts · 182 lines",
                    "  1: import { createHash } from \"node:crypto\"\n"
                    "  2:\n"
                    "  3: export async function request(url: string, init?: RequestInit) {\n"
                    "  4:   const res = await fetch(url, init)\n"
                    "  5:   if (!res.ok) throw new HttpError(res.status, await res.text())\n"
                    "  6:   return res.json()\n"
                    "  7: }",
                    true, false);
        chat_rows.push_back(std::move(read1));
    }
    {
        ChatRow read2 =
            makeRow("m-5", "tool", "Read", "", "⚙", "tests/api/client.test.ts · 96 lines",
                    " 14: test(\"returns parsed json\", async () => {\n"
                    " 15:   const res = await request(\"/items\")\n"
                    " 16:   expect(res).toEqual({ items: [] })\n"
                    " 17: })",
                    true, false);
        chat_rows.push_back(std::move(read2));
    }
    chat_rows.push_back(makeRow(
        "m-6", "assistant", "assistant",
        "I found two gaps: no timeout handling and tests assume fetch is called once. I'll add a "
        "bounded retry helper with exponential backoff and jitter for idempotent requests, then "
        "extend the tests to cover 429/503 responses."));
    {
        ChatRow edit =
            makeRow("m-7", "tool", "Edit", "", "✎", "src/api/client.ts · +42 −6",
                    "  3: export async function request(url: string, init?: RequestInit) {\n"
                    "  4: -  const res = await fetch(url, init)\n"
                    "  5: -  if (!res.ok) throw new HttpError(res.status)\n"
                    "  4: +  const res = await fetchWithRetry(url, init)\n"
                    "  5: +  if (!res.ok) throw new HttpError(res.status, await res.text())",
                    true, false);
        chat_rows.push_back(std::move(edit));
    }
    chat_rows.push_back(makeRow(
        "m-8", "assistant", "assistant",
        "Implemented `fetchWithRetry` with up to 4 attempts, 250ms→2s exponential backoff and "
        "jitter; only idempotent methods retry. Added tests for 429, 503 and exhausted retries."));

    todo_rows = {
        TodoRow{"todo-1", "Inspect fetch client and tests", "done", "☑", "todo-done"},
        TodoRow{"todo-2", "Add bounded retry policy", "in_progress", "◐", "todo-active"},
        TodoRow{"todo-3", "Cover 429/503 retries with tests", "pending", "☐", "todo-pending"},
        TodoRow{"todo-4", "Run npm test and lint", "pending", "☐", "todo-pending"},
    };
    task_rows = {
        TaskRow{"task-1", "generation@1.0.0", "done", "task-done"},
        TaskRow{"task-2", "tool@1.0.0 · wait approval", "waiting", "task-waiting"},
    };

    model_items = {
        ModelItem{"opencode-go/glm-5.2", "opencode-go", "OpenCode Go", "GLM-5.2",
                  "opencode-go/glm-5.2", "128k", "思考 / $0.20/M", "", true, false, true, true},
        ModelItem{"opencode-go/glm-5.2-air", "opencode-go", "OpenCode Go", "GLM-5.2 Air",
                  "opencode-go/glm-5.2-air", "128k", "快速 / 免费", "", false, true, true, false},
        ModelItem{"opencode-go/kimi-k2.5", "opencode-go", "OpenCode Go", "Kimi K2.5",
                  "opencode-go/kimi-k2.5", "256k", "思考 / $0.15/M", "", true, false, true, false},
        ModelItem{"opencode-go/minimax-m3", "opencode-go", "OpenCode Go", "MiniMax M3",
                  "opencode-go/minimax-m3", "200k", "通用 / $0.10/M", "", false, false, true,
                  false},
        ModelItem{"anthropic/claude-sonnet-4-6", "anthropic", "Anthropic", "Claude Sonnet 4.6",
                  "anthropic/claude-sonnet-4-6", "200k", "思考 / 需凭证", "", true, false, false,
                  false},
        ModelItem{"openai/gpt-5.3-codex", "openai", "OpenAI", "GPT-5.3 Codex",
                  "openai/gpt-5.3-codex", "400k", "思考 / 需凭证", "", true, false, false, false},
        ModelItem{"opencode-go/deepseek-v4", "opencode-go", "OpenCode Go", "DeepSeek V4",
                  "opencode-go/deepseek-v4", "128k", "思考 / $0.28/M", "", true, false, true,
                  false},
    };

    session_items = {
        SessionItem{"s-1", "Add retry handling to fetch client", "~/projects/demo/fetch-client",
                    "opencode-go/glm-5.2", "just now", "", true},
        SessionItem{"s-2", "Fix flaky websocket reconnect test", "~/projects/demo/fetch-client",
                    "opencode-go/kimi-k2.5", "12m ago", "", false},
        SessionItem{"s-3", "Refactor CLI config loader", "~/projects/demo/tooling",
                    "anthropic/claude-sonnet-4-6", "1h ago", "", false},
        SessionItem{"s-4", "Investigate memory growth in worker", "~/projects/demo/worker",
                    "opencode-go/glm-5.2", "yesterday", "", false},
    };

    command_items = {
        CommandItem{"cmd-model", "model", "/model [name]", "选择模型或按名称/筛选切换", ""},
        CommandItem{"cmd-effort", "effort", "/effort <off|low|medium|high|max>", "设置推理强度",
                    ""},
        CommandItem{"cmd-compact", "compact", "/compact [instructions]", "压缩当前上下文", ""},
        CommandItem{"cmd-access", "access", "/access <full|sandbox>", "切换访问围栏模式", ""},
        CommandItem{"cmd-approval", "approval", "/approval <auto|ask>", "切换审批模式", ""},
        CommandItem{"cmd-fork", "fork", "/fork [entryId]", "从当前会话 fork 新会话", ""},
        CommandItem{"cmd-rename", "rename", "/rename <title>", "重命名当前会话", ""},
        CommandItem{"cmd-export", "export", "/export [md|jsonl]", "导出当前会话转录", ""},
        CommandItem{"cmd-login", "login", "/login", "打开 OpenCode 登录卡", ""},
        CommandItem{"cmd-new", "new", "/new", "新建会话", ""},
        CommandItem{"cmd-sessions", "sessions", "/sessions", "打开会话列表", ""},
        CommandItem{"cmd-inspect", "inspect", "/inspect", "打开任务/文档/recipe 检查面板", ""},
        CommandItem{"cmd-help", "help", "/help", "查看快捷键与命令", ""},
        CommandItem{"cmd-sidebar", "sidebar", "/sidebar", "切换侧栏显示", ""},
        CommandItem{"cmd-quit", "quit", "/quit", "退出 TUI", ""},
    };

    inspect_tasks = {
        InspectListItem{"it-1", "t-12-0  generation@1.0.0  running  phase=request", "inspect-ok"},
        InspectListItem{"it-2",
                        "t-13-0  tool@1.0.0        waiting  waitingOn=signal:approval:b3f1c9a2d4e8",
                        "inspect-warn"},
        InspectListItem{"it-3",
                        "t-13-1  tool@1.0.0        waiting  waitingOn=signal:approval:77ab2f01c9de",
                        "inspect-warn"},
        InspectListItem{"it-4", "t-14-0  subagent@1.0.0    done     result={ok:true}",
                        "inspect-dim"},
        InspectListItem{"it-5", "t-15-0  compact@1.0.0     done     summary=18 turns → 2.1k tokens",
                        "inspect-dim"},
    };
    inspect_docs = {
        InspectListItem{
            "id-1",
            "meta      sessionId=s-1  title=Add retry handling…  cwd=~/projects/demo/fetch-client",
            "inspect-dim"},
        InspectListItem{"id-2",
                        "agent     model=glm-5.2  provider=opencode-go  effort=high  extensions=13",
                        "inspect-dim"},
        InspectListItem{"id-3",
                        "live      status=waiting  step=4  tools=[tool read/read/edit]  "
                        "pendingGate=b3f1c9a2d4e8",
                        "inspect-warn"},
        InspectListItem{"id-4", "inbox     2 items (1 queued follow_up)", "inspect-dim"},
        InspectListItem{"id-5",
                        "usage     input=18420  output=3120  cacheRead=15800  cacheWrite=900  "
                        "contextTokens=42300",
                        "inspect-dim"},
        InspectListItem{"id-6", "todo      groups=2  active=t-2  done=5/12", "inspect-dim"},
        InspectListItem{"id-7", "textfile  src/api/client.ts  tests/api/client.test.ts  todo",
                        "inspect-dim"},
    };
    inspect_recipe = {
        InspectListItem{"ir-1", "recipe r-18-0  model=glm-5.2  effort=high", "inspect-dim"},
        InspectListItem{"ir-2",
                        "  sections: preamble, tools, harness, environment, project_context, "
                        "discipline, finishing, context-management",
                        "inspect-dim"},
        InspectListItem{
            "ir-3", "  tools(9): Read, Write, Edit, Ls, Grep, Glob, Bash, todo_read, todo_write",
            "inspect-dim"},
        InspectListItem{"ir-4", "  bytesHash=9f2c41d7b3a8c5e1  cacheBreakpoints=3", "inspect-ok"},
        InspectListItem{"ir-5", "  registrySnapshot=13 bundles  prompt doc synced at seq 47",
                        "inspect-dim"},
    };
    inspect_events = {
        InspectListItem{"ie-1", "view.commit  seq=47  entries=+2  docs=[live, inbox, todo]",
                        "inspect-dim"},
        InspectListItem{"ie-2", "live.patch   run=run-18  deltas=+text_delta 30ms ago",
                        "inspect-dim"},
        InspectListItem{"ie-3", "event        approval_resolved  key=b3f1c9a2d4e8  decision=allow",
                        "inspect-ok"},
        InspectListItem{"ie-4", "task.changed t-13-0  running → waiting", "inspect-dim"},
        InspectListItem{"ie-5", "wake         active=true  at=now+1200ms", "inspect-dim"},
    };

    subagent_title = "explore · 搜索 retry 相关测试与实现（subagent s-2）";
    subagent_rows = {
        makeRow("sa-1", "user", "you",
                "Find existing retry/backoff helpers and tests in this repo."),
        makeRow("sa-2", "assistant", "assistant",
                "Searching for retry/backoff symbols across src and tests…"),
        makeRow("sa-3", "tool", "Grep", "", "⚙", "pattern=\"retry|backoff\" · 7 matches",
                "src/api/client.ts:4\nsrc/api/retry.ts:1\nsrc/api/client.ts:9\nsrc/utils/"
                "backoff.ts:12\n"
                "tests/api/client.test.ts:17\ntests/api/retry.test.ts:4\ntests/utils/"
                "backoff.test.ts:21",
                true, false),
        makeRow("sa-4", "assistant", "assistant",
                "Found src/utils/backoff.ts (exponential jitter helper) and "
                "tests/utils/backoff.test.ts. "
                "No retry logic exists in the fetch client yet."),
    };

    help_items = {
        HelpItem{"h-1", "Enter", "发送输入（空闲 = prompt；运行中 = follow_up）"},
        HelpItem{"h-2", "Shift+Enter", "在输入框中换行（终端支持时）；粘贴多行也会保留换行"},
        HelpItem{"h-3", "Ctrl+G", "运行中发送 steer 引导当前回合"},
        HelpItem{"h-4", "Esc", "关闭弹层 / 拒绝审批 / 取消登录；不直接退出应用"},
        HelpItem{"h-5", "Ctrl+C", "运行中 abort；输入非空清空；空输入退出"},
        HelpItem{"h-6", "Ctrl+P", "打开命令面板（模糊筛选命令）"},
        HelpItem{"h-7", "Ctrl+O", "打开会话列表（筛选 / 打开 / 新建）"},
        HelpItem{"h-8", "Ctrl+B", "切换右侧栏（会话信息 / Todo / Tasks / 快捷键）"},
        HelpItem{
            "h-9", "Ctrl+X",
            "leader 前缀：m 模型 · l 会话 · n 新建 · i 检查面板 · p 命令面板 · b 侧栏 · q 退出"},
        HelpItem{"h-10", "F1", "打开本帮助"},
        HelpItem{"h-11", "Tab", "slash 命令补全（输入 / 开头时）；否则移动焦点"},
        HelpItem{"h-12", "PageUp / PageDown", "滚动对话转录"},
        HelpItem{"h-13", "↑ / ↓", "输入框为空时翻阅发送历史（弹层中移动选择）"},
        HelpItem{"h-14", "y / Enter  ·  n / Esc", "审批卡：允许 / 拒绝"},
        HelpItem{"h-15", "鼠标", "点击工具卡展开/折叠；点击 Todo 切换；点击行/按钮操作；滚轮滚动"},
        HelpItem{"h-16", "/model  /effort  /compact", "模型目录、推理强度、上下文压缩"},
        HelpItem{"h-17", "/fork  /rename  /export", "Fork 会话、重命名、导出 Markdown/JSONL"},
        HelpItem{"h-18", "/login  /sessions  /inspect", "登录卡、会话列表、检查面板"},
        HelpItem{"h-19", "/new  /help  /quit", "新建、帮助、退出"},
    };

    login_providers = {
        LoginProviderRow{"opencode-go", "OpenCode Go", "已登录 · dev@example.com @ personal",
                         "pick-selected"},
        LoginProviderRow{"opencode", "OpenCode Zen", "未登录", ""},
        LoginProviderRow{"anthropic", "Anthropic", "已登录 · key ****3f2a", ""},
        LoginProviderRow{"openai", "OpenAI", "未登录", ""},
    };

    rebuildDerived();
}

void TuiApp::rebuildDerived() {
    filterModelsRows();
    filterSessionsRows();
    filterCommandsRows();
    filterSlashRows();
    refreshLoginProviders();
}

bool TuiApp::Digest() {
    if (isReal()) schedulePoll();
    rebuildDerived();
    bool changed = rtxui::Component<TuiApp>::Digest();
    if (pending_scroll_bottom) {
        pending_scroll_bottom = false;
        QueryElement("#transcript").SetScrollY(1000000);
    }
    return changed;
}

void TuiApp::filterModelsRows() {
    model_rows.clear();
    const std::vector<std::string> tokens = tokensOf(model_filter);
    for (ModelItem item : model_items) {
        if (!allTokensMatch(item.route_key + " " + item.provider + " " + item.provider_name + " " +
                                item.id + " " + item.name,
                            tokens)) {
            continue;
        }
        item.current = item.route_key == current_model_key;
        item.css_class.clear();
        model_rows.push_back(std::move(item));
    }
    if (model_rows.empty()) {
        model_selected = 0;
    } else if (std::cmp_greater_equal(model_selected, model_rows.size())) {
        model_selected = static_cast<int>(model_rows.size()) - 1;
    }
    model_selected = std::max(model_selected, 0);
    for (std::size_t i = 0; i < model_rows.size(); ++i) {
        std::string cls;
        if (std::cmp_equal(i, model_selected)) cls += "pick-selected";
        if (model_rows[i].current) {
            if (!cls.empty()) cls += " ";
            cls += "pick-current";
        }
        if (!model_rows[i].has_key && !model_rows[i].free) {
            if (!cls.empty()) cls += " ";
            cls += "pick-no-key";
        }
        model_rows[i].css_class = std::move(cls);
    }
}

void TuiApp::filterSessionsRows() {
    session_rows.clear();
    const std::vector<std::string> tokens = tokensOf(session_filter);
    for (SessionItem item : session_items) {
        if (!allTokensMatch(item.title + " " + item.cwd + " " + item.model + " " + item.id,
                            tokens)) {
            continue;
        }
        item.css_class.clear();
        session_rows.push_back(std::move(item));
    }
    if (session_rows.empty()) {
        session_selected = 0;
    } else if (std::cmp_greater_equal(session_selected, session_rows.size())) {
        session_selected = static_cast<int>(session_rows.size()) - 1;
    }
    session_selected = std::max(session_selected, 0);
    for (std::size_t i = 0; i < session_rows.size(); ++i) {
        session_rows[i].css_class = std::cmp_equal(i, session_selected) ? "pick-selected" : "";
    }
}

void TuiApp::filterCommandsRows() {
    command_rows.clear();
    const std::vector<std::string> tokens = tokensOf(command_filter);
    for (CommandItem item : command_items) {
        if (!allTokensMatch(item.name + " " + item.summary + " " + item.usage, tokens)) {
            continue;
        }
        command_rows.push_back(std::move(item));
    }
    if (command_rows.empty()) {
        command_selected = 0;
    } else if (std::cmp_greater_equal(command_selected, command_rows.size())) {
        command_selected = static_cast<int>(command_rows.size()) - 1;
    }
    command_selected = std::max(command_selected, 0);
    for (std::size_t i = 0; i < command_rows.size(); ++i) {
        command_rows[i].css_class = std::cmp_equal(i, command_selected) ? "pick-selected" : "";
    }
}

void TuiApp::filterSlashRows() {
    slash_rows.clear();
    if (draft.empty() || draft[0] != '/') return;
    for (const char ch : draft) {
        if (std::isspace(static_cast<unsigned char>(ch)) != 0) return;
    }
    const std::string query = toLower(draft.substr(1));
    for (const CommandItem &item : command_items) {
        if (!query.empty() && !item.name.starts_with(query)) continue;
        CommandItem row = item;
        row.css_class = slash_rows.empty() ? "slash-active" : "";
        row.id = "slash-" + item.id;
        slash_rows.push_back(std::move(row));
    }
}

void TuiApp::showToast(std::string message) {
    toast_message = std::move(message);
    show_toast = false;
    rtxui::PostTask([this] { show_toast = true; });
}

void TuiApp::scrollTranscriptToBottom() {
    rtxui::PostTask([this] {
        auto transcript = QueryElement("#transcript");
        transcript.SetScrollY(1000000);
    });
}

void TuiApp::scrollTranscriptBy(int delta) {
    auto transcript = QueryElement("#transcript");
    const int current = transcript.scroll_y();
    transcript.SetScrollY(std::max(0, current + delta));
}

bool TuiApp::liveVisible() const { return streaming || !live_text.empty(); }

bool TuiApp::hasLiveThinking() const { return !live_thinking.empty(); }

bool TuiApp::emptyConversation() const { return chat_rows.empty() && !liveVisible(); }

bool TuiApp::hasQueue() const { return !queue_items.empty(); }

bool TuiApp::hasRunFailure() const { return has_failure && !failure_text.empty(); }

std::string TuiApp::failurePanelClass() const {
    return hasRunFailure() ? "failure-strip" : "failure-strip hidden";
}

std::string TuiApp::queuePanelClass() const {
    return queue_items.empty() ? "queue-panel hidden" : "queue-panel";
}

std::string TuiApp::gatePanelClass() const {
    return gate_active ? "gate-card" : "gate-card hidden";
}

std::string TuiApp::slashPanelClass() const {
    return slash_rows.empty() ? "slash-panel hidden" : "slash-panel";
}

bool TuiApp::composerActive() const {
    return !gate_active && !show_help && !show_model_picker && !show_sessions && !show_palette &&
           !show_inspect && !show_subagent && !login_visible;
}

std::string TuiApp::composerDisabledText() const {
    if (gate_active) return "等待审批：y/Enter 允许，n/Esc 拒绝";
    if (login_visible) return "登录对话框打开中…";
    if (show_model_picker) return "模型选择中…";
    if (show_sessions) return "会话列表中…";
    if (show_palette) return "命令面板打开中…";
    if (show_inspect) return "检查面板打开中…";
    if (show_subagent) return "正在查看只读子代理会话…";
    if (show_help) return "帮助打开中…";
    return "输入框不可用";
}

std::string TuiApp::composerHint() const {
    if (gate_active) return "审批：y / Enter 允许 · n / Esc 拒绝";
    if (streaming) {
        return "运行中 · Enter 排队 follow_up · Ctrl+G steer · Esc/Ctrl+C 中止";
    }
    return "Enter 发送 · Shift+Enter 换行 · / 命令 · Tab 补全";
}

std::string TuiApp::statusClass() const {
    if (run_status == "running") return "status status-running";
    if (run_status == "waiting") return "status status-waiting";
    return "status status-idle";
}

bool TuiApp::hasSlashRows() const { return !slash_rows.empty(); }

std::string TuiApp::modelCountLabel() const {
    if (isReal() && model_items.empty() && !model_catalog_loaded) return "正在加载模型目录…";
    if (isReal() && model_items.empty() && !model_catalog_error.empty()) {
        return "模型目录不可用：" + model_catalog_error;
    }
    return std::to_string(model_rows.size()) + " / " + std::to_string(model_items.size()) +
           " 个模型";
}

std::string TuiApp::modelStatusText() const {
    if (session_model.empty()) return "no model";
    if (session_provider.empty()) return session_model;
    if (session_model.starts_with(session_provider + "/")) return session_model;
    return session_provider + "/" + session_model;
}

std::string TuiApp::loadEarlierClass() const {
    if (isReal()) {
        return backend_->has_before ? "load-earlier" : "load-earlier hidden";
    }
    return "load-earlier hidden";
}

std::string TuiApp::sidebarFooterText() const {
    return isReal() ? "Thinking · runtime session" : "RTXUI prototype · mock data";
}

std::string TuiApp::inspectTabTasksClass() const {
    return inspect_tab == 0 ? "tab-btn tab-active" : "tab-btn";
}
std::string TuiApp::inspectTabDocsClass() const {
    return inspect_tab == 1 ? "tab-btn tab-active" : "tab-btn";
}
std::string TuiApp::inspectTabRecipeClass() const {
    return inspect_tab == 2 ? "tab-btn tab-active" : "tab-btn";
}
std::string TuiApp::inspectTabEventsClass() const {
    return inspect_tab == 3 ? "tab-btn tab-active" : "tab-btn";
}
bool TuiApp::inspectTabTasks() const { return inspect_tab == 0; }
bool TuiApp::inspectTabDocs() const { return inspect_tab == 1; }
bool TuiApp::inspectTabRecipe() const { return inspect_tab == 2; }
bool TuiApp::inspectTabEvents() const { return inspect_tab == 3; }

bool TuiApp::loginIsForm() const { return login_kind == 1; }
bool TuiApp::loginIsCode() const { return login_kind == 2; }
bool TuiApp::loginIsSuccess() const { return login_kind == 3; }
bool TuiApp::loginIsError() const { return login_kind == 4; }
bool TuiApp::loginIsCancelled() const { return login_kind == 5; }
bool TuiApp::loginIsExpired() const { return login_kind == 6; }

std::string TuiApp::loginTitle() const { return "OpenCode 登录 · " + loginKindName(login_kind); }

std::string TuiApp::loginProviderLabel() const {
    return login_provider_label_value.empty() ? login_provider_id : login_provider_label_value;
}

std::string TuiApp::loginProviderStatus() const { return login_provider_id; }

std::string TuiApp::loginCodeHint() const {
    if (login_copied) return "已复制验证码到剪贴板 · o 打开链接 · Esc 取消";
    return "c 复制验证码 · o 打开验证链接 · Esc 取消";
}

void TuiApp::setLoginKind(int kind) { login_kind = kind; }

void TuiApp::ToggleSidebar() { sidebar_open = !sidebar_open; }

void TuiApp::OpenHelp() { show_help = true; }

void TuiApp::CloseHelp() { show_help = false; }

void TuiApp::OpenSessions() {
    if (isReal()) {
        Json listed;
        std::string error;
        if (!backend_->listSessions(&listed, &error)) {
            showToast("加载会话列表失败：" + error);
            return;
        }
        session_items.clear();
        if (const Json *sessions = field(listed, "sessions");
            sessions != nullptr && sessions->isArray()) {
            for (const auto &item : sessions->asArray()) {
                SessionItem row;
                row.id = stringField(item, "sessionId");
                if (row.id.empty()) continue;
                row.title = stringField(item, "title", "New session");
                row.cwd = stringField(item, "cwd");
                row.model = stringField(item, "model");
                row.updated_at = intField(item, "updatedAt", 0);
                row.updated = formatTimestamp(row.updated_at);
                row.current = row.id == backend_->session_id;
                session_items.push_back(std::move(row));
            }
        }
        std::ranges::sort(session_items, [](const SessionItem &a, const SessionItem &b) {
            if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
            return a.id < b.id;
        });
        session_filter.clear();
        session_selected = 0;
        for (std::size_t i = 0; i < session_items.size(); ++i) {
            if (session_items[i].current) {
                session_selected = static_cast<int>(i);
                break;
            }
        }
        show_sessions = true;
        rebuildDerived();
        return;
    }
    session_filter.clear();
    session_selected = 0;
    show_sessions = true;
    rebuildDerived();
}

void TuiApp::CloseSessions() { show_sessions = false; }

void TuiApp::OpenPalette() {
    command_filter.clear();
    command_selected = 0;
    show_palette = true;
    rebuildDerived();
}

void TuiApp::ClosePalette() { show_palette = false; }

void TuiApp::OpenModels() {
    if (isReal()) {
        model_filter.clear();
        model_selected = 0;
        show_model_picker = true;
        rebuildDerived();
        if (model_items.empty()) requestCatalog();
        return;
    }
    model_filter.clear();
    model_selected = 0;
    show_model_picker = true;
    rebuildDerived();
    showToast("模型目录已加载（7 个 mock 模型）");
}

void TuiApp::CloseModels() { show_model_picker = false; }

void TuiApp::OpenInspect() {
    if (isReal()) rebuildInspect();
    inspect_tab = 0;
    show_inspect = true;
}

void TuiApp::CloseInspect() { show_inspect = false; }

void TuiApp::SetInspectTab(int tab) { inspect_tab = std::clamp(tab, 0, 3); }

void TuiApp::OpenSubagent() {
    if (isReal()) {
        const std::string child = findSubagentSession();
        if (child.empty()) {
            showToast("当前没有子代理会话");
            return;
        }
        std::string error;
        if (!backend_->openSubagentView(child, &error)) {
            showToast("打开子代理会话失败：" + error);
            return;
        }
        expanded_subagent_ids_.clear();
        subagent_title = "子代理会话（只读） · " + child;
        rebuildSubagentRows();
        show_subagent = true;
        return;
    }
    show_subagent = true;
}

void TuiApp::CloseSubagent() {
    if (isReal()) {
        (void)backend_->closeSubagentView();
        subagent_rows.clear();
        subagent_title.clear();
    }
    show_subagent = false;
}

void TuiApp::OpenLogin() {
    if (isReal()) {
        login_visible = true;
        login_kind = 1;
        login_selected = 0;
        login_api_key_open = false;
        login_api_key.clear();
        login_copied = false;
        login_error.clear();
        login_user_code.clear();
        login_uri.clear();
        login_provider_id.clear();
        login_provider_label_value.clear();
        login_providers.clear();
        if (!invokeAsync("login")) {
            showToast("打开登录失败：host 不可用");
            login_visible = false;
            login_kind = 0;
        }
        return;
    }
    login_visible = true;
    login_kind = 1;
    login_selected = 0;
    login_api_key_open = false;
    login_api_key.clear();
    login_copied = false;
    login_error.clear();
    login_provider_id = login_providers.empty() ? "" : login_providers[0].id;
    login_provider_label_value = login_providers.empty() ? "" : login_providers[0].label;
    refreshLoginProviders();
}

void TuiApp::CloseLogin() {
    login_visible = false;
    login_kind = 0;
    login_api_key_open = false;
    login_api_key.clear();
    login_error.clear();
}

void TuiApp::ToggleRow(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= chat_rows.size()) return;
    ChatRow &row = chat_rows[static_cast<std::size_t>(index)];
    if (!row.expandable) return;
    row.expanded = !row.expanded;
    if (row.expanded)
        expanded_ids_.insert(row.id);
    else
        expanded_ids_.erase(row.id);
}

void TuiApp::RetryUncertain(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= chat_rows.size()) return;
    if (isReal()) {
        showToast("effect_uncertain 已交给模型/用户决定：可发送消息要求重试或跳过");
        return;
    }
    ChatRow &row = chat_rows[static_cast<std::size_t>(index)];
    if (row.kind != "uncertain") return;
    row.body = "已请求重试：等待模型/工具重新执行 uncertain effect…";
    row.kind = "system";
    row.who = "system";
    row.css_class = "msg-system";
    row.show_body = true;
    row.expandable = false;
    row.expanded = false;
    row.detail.clear();
    showToast("已标记重试（原型）");
}

void TuiApp::SkipUncertain(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= chat_rows.size()) return;
    if (isReal()) {
        showToast("effect_uncertain 已交给模型/用户决定：可发送消息要求重试或跳过");
        return;
    }
    ChatRow &row = chat_rows[static_cast<std::size_t>(index)];
    if (row.kind != "uncertain") return;
    row.body = "已跳过 uncertain effect，继续执行。";
    row.kind = "system";
    row.who = "system";
    row.css_class = "msg-system";
    row.show_body = true;
    row.expandable = false;
    row.expanded = false;
    row.detail.clear();
    showToast("已跳过（原型）");
}

void TuiApp::ToggleTodo(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= todo_rows.size()) return;
    if (isReal()) {
        showToast("Todo 计划由会话扩展与模型维护（只读展示）");
        return;
    }
    TodoRow &todo = todo_rows[static_cast<std::size_t>(index)];
    if (todo.status == "done") {
        todo.status = "pending";
        todo.glyph = "☐";
        todo.css_class = "todo-pending";
    } else if (todo.status == "in_progress") {
        todo.status = "done";
        todo.glyph = "☑";
        todo.css_class = "todo-done";
    } else {
        todo.status = "in_progress";
        todo.glyph = "◐";
        todo.css_class = "todo-active";
    }
    showToast("Todo 已更新（原型）：" + todo.title);
}

void TuiApp::ApproveGate() {
    if (!gate_active) return;
    if (isReal()) {
        std::string error;
        if (!submitHost("approval",
                        thinking::kernel::objectOf({{"session", Json(backend_->session_id)},
                                                    {"key", Json(gate_key)},
                                                    {"decision", Json("allow")}}),
                        nullptr, &error)) {
            showToast("审批失败：" + error);
        }
        return;
    }
    gate_active = false;
    has_failure = false;
    failure_text.clear();
    ChatRow row = makeRow("gate-ok-" + std::to_string(++row_seq), "tool", "Bash", "", "⚙",
                          "npm test -- --runInBand · exit 0", "42 passed (0.8s)", true, false);
    row.detail = "42 passed (0.8s)";
    chat_rows.push_back(std::move(row));
    chat_rows.push_back(
        makeRow("gate-ok-msg-" + std::to_string(++row_seq), "assistant", "assistant",
                "Tests are green. Retry handling is covered and the suite passes."));
    run_status = "idle";
    showToast("已允许 Bash，测试通过 ✓");
    scrollTranscriptToBottom();
}

void TuiApp::DenyGate() {
    if (!gate_active) return;
    if (isReal()) {
        std::string error;
        if (!submitHost("approval",
                        thinking::kernel::objectOf({{"session", Json(backend_->session_id)},
                                                    {"key", Json(gate_key)},
                                                    {"decision", Json("deny")}}),
                        nullptr, &error)) {
            showToast("审批失败：" + error);
        }
        return;
    }
    gate_active = false;
    ChatRow row = makeRow("gate-deny-" + std::to_string(++row_seq), "tool_error", "Bash", "", "✗",
                          "npm test -- --runInBand · denied", "user denied", true, false);
    row.detail = "denied by user";
    chat_rows.push_back(std::move(row));
    chat_rows.push_back(
        makeRow("gate-deny-msg-" + std::to_string(++row_seq), "assistant", "assistant",
                "Understood — I won't run the test suite. I'll adjust the approach instead."));
    run_status = "idle";
    showToast("已拒绝审批（原型）");
    scrollTranscriptToBottom();
}

void TuiApp::SubmitComposer() {
    const std::string raw = draft;
    std::string trimmed = raw;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front())) != 0) {
        trimmed.erase(trimmed.begin());
    }
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back())) != 0) {
        trimmed.pop_back();
    }
    if (trimmed.empty()) return;
    if (!trimmed.empty() && trimmed[0] == '/') {
        executeSlashCommand(trimmed);
        draft.clear();
        ++draft_epoch;
        return;
    }
    draft.clear();
    ++draft_epoch;
    history_index = -1;
    history_stash.clear();
    prompt_history.push_back(trimmed);
    if (isReal()) {
        if (backend_->session_id.empty()) {
            showToast("没有打开的会话");
            return;
        }
        if (backend_->read_only) {
            showToast("只读会话不能发送输入");
            return;
        }
        const bool busy =
            backend_->wake_active || run_status == "running" || run_status == "waiting";
        const std::string mode = busy ? "follow_up" : "prompt";
        std::string error;
        if (!submitHost("sendInput",
                        thinking::kernel::objectOf({{"session", Json(backend_->session_id)},
                                                    {"text", Json(trimmed)},
                                                    {"mode", Json(mode)}}),
                        nullptr, &error)) {
            showToast("发送失败：" + error);
        }
        return;
    }
    if (streaming) {
        queueInput("follow_up", trimmed);
        return;
    }
    chat_rows.push_back(makeRow("u-" + std::to_string(++row_seq), "user", "you", trimmed));
    scrollTranscriptToBottom();
    startMockStream(trimmed);
}

void TuiApp::queueInput(std::string kind, std::string text) {
    QueueItem item;
    item.id = "q-" + std::to_string(++queued_seq);
    item.kind = std::move(kind);
    item.content = std::move(text);
    item.css_class = "queue-" + item.kind;
    queue_items.push_back(std::move(item));
    showToast("已排队 " + queue_items.back().kind);
}

void TuiApp::deliverQueuedInput() {
    if (queue_items.empty()) return;
    QueueItem item = std::move(queue_items.front());
    queue_items.erase(queue_items.begin());
    const std::string kind = item.kind;
    const std::string content = item.content;
    chat_rows.push_back(makeRow("u-" + std::to_string(++row_seq), "user", "you", content));
    chat_rows.push_back(makeRow("q-note-" + std::to_string(++row_seq), "system", "system",
                                "（deferred · 已投递 " + kind + " 输入）"));
    scrollTranscriptToBottom();
    startMockStream(content);
}

void TuiApp::startMockStream(std::string prompt) {
    ++stream_generation;
    const int generation = stream_generation;
    streaming = true;
    run_status = "running";
    has_failure = false;
    failure_text.clear();
    live_text.clear();
    live_thinking.clear();
    stream_chunks.clear();
    stream_chunk_index = 0;

    std::string response;
    if (prompt.contains("test") || prompt.contains("测试")) {
        response =
            "I'll add focused tests for the retry policy: a 503 followed by success, a 429 with "
            "Retry-After, and a case where all attempts are exhausted. I'll also assert that "
            "non-idempotent requests are never retried.";
    } else if (prompt.contains('/')) {
        response =
            "Sure — I'll inspect the relevant files, summarize what I find, and propose the "
            "smallest safe change before editing anything.";
    } else {
        response =
            "Got it. I'll break this into steps, check the relevant code first, and keep the "
            "changes small and tested. Starting with a quick read of the project layout and "
            "current test configuration.";
    }
    for (std::size_t i = 0; i < response.size(); i += 6) {
        stream_chunks.push_back(response.substr(i, 6));
    }
    live_thinking = "Thinking about the request…";
    scrollTranscriptToBottom();
    rtxui::PostDelayedTask(
        [this, generation] {
            if (generation != stream_generation) return;
            streamTick(generation);
        },
        std::chrono::milliseconds(420));
}

void TuiApp::streamTick(int generation) {
    if (generation != stream_generation || !streaming) return;
    if (!stream_chunks.empty()) {
        live_thinking.clear();
    }
    if (stream_chunk_index >= stream_chunks.size()) {
        finishMockStream();
        return;
    }
    live_text += stream_chunks[stream_chunk_index++];
    if ((stream_chunk_index % 3) == 0) {
        live_text.push_back(' ');
    }
    scrollTranscriptToBottom();
    rtxui::PostDelayedTask(
        [this, generation] {
            if (generation != stream_generation) return;
            streamTick(generation);
        },
        std::chrono::milliseconds(36));
}

void TuiApp::finishMockStream() {
    if (!streaming) return;
    streaming = false;
    live_thinking.clear();
    const std::string completed = live_text;
    live_text.clear();
    chat_rows.push_back(
        makeRow("a-" + std::to_string(++row_seq), "assistant", "assistant", completed));

    // 演示：第一次完成流式回复后触发审批卡，模拟模型请求执行 Bash 工具。
    if (next_stream_needs_gate) {
        next_stream_needs_gate = false;
        gate_active = true;
        gate_tool = "Bash";
        gate_args = "{\"command\":\"npm test -- --runInBand\",\"timeoutMs\":120000}";
        gate_key = "b3f1c9a2d4e8";
        run_status = "waiting";
        showToast("工具调用等待审批（y/Enter 允许，n/Esc 拒绝）");
        scrollTranscriptToBottom();
        return;
    }
    if (!queue_items.empty()) {
        deliverQueuedInput();
        return;
    }
    run_status = "idle";
    scrollTranscriptToBottom();
}

void TuiApp::AbortRun() {
    if (isReal()) {
        if (backend_->session_id.empty()) return;
        std::string error;
        if (!submitHost("abort",
                        thinking::kernel::objectOf({{"session", Json(backend_->session_id)}}),
                        nullptr, &error)) {
            showToast("中止失败：" + error);
        }
        return;
    }
    if (gate_active) {
        gate_active = false;
        run_status = "idle";
        showToast("已取消等待审批");
        return;
    }
    if (!streaming) return;
    ++stream_generation;
    streaming = false;
    live_text.clear();
    live_thinking.clear();
    queue_items.clear();
    run_status = "idle";
    has_failure = true;
    failure_text = "aborted (mock)";
    chat_rows.push_back(makeRow("sys-abort-" + std::to_string(++row_seq), "system", "system",
                                "run aborted · runFailure=aborted（原型）"));
    showToast("已中止当前运行");
    scrollTranscriptToBottom();
}

void TuiApp::changeModelByKey(int delta) {
    if (model_rows.empty()) return;
    const int count = static_cast<int>(model_rows.size());
    model_selected = (model_selected + delta + count) % count;
}

void TuiApp::changeSessionByKey(int delta) {
    if (session_rows.empty()) return;
    const int count = static_cast<int>(session_rows.size());
    session_selected = (session_selected + delta + count) % count;
}

void TuiApp::changeCommandByKey(int delta) {
    if (command_rows.empty()) return;
    const int count = static_cast<int>(command_rows.size());
    command_selected = (command_selected + delta + count) % count;
}

void TuiApp::changeLoginSelection(int delta) {
    if (login_providers.empty()) return;
    const int count = static_cast<int>(login_providers.size());
    login_selected = (login_selected + delta + count) % count;
    if (login_selected >= 0 && static_cast<std::size_t>(login_selected) < login_providers.size()) {
        login_provider_id = login_providers[static_cast<std::size_t>(login_selected)].id;
        login_provider_label_value =
            login_providers[static_cast<std::size_t>(login_selected)].label;
    }
    refreshLoginProviders();
}

void TuiApp::PickModel(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= model_rows.size()) return;
    const ModelItem item = model_rows[static_cast<std::size_t>(index)];
    if (isReal()) {
        if (backend_->session_id.empty()) return;
        std::string error;
        if (!submitHost("setModel",
                        thinking::kernel::objectOf({{"session", Json(backend_->session_id)},
                                                    {"provider", Json(item.provider)},
                                                    {"model", Json(item.route_key)}}),
                        nullptr, &error)) {
            showToast("切换模型失败：" + error);
            return;
        }
        current_model_key = item.route_key;
        session_provider = item.provider;
        session_model = item.route_key;
        show_model_picker = false;
        showToast("已切换模型：" + item.name + "（" + item.route_key + "）");
        return;
    }
    current_model_key = item.route_key;
    session_provider = item.provider;
    session_model = item.name;
    show_model_picker = false;
    showToast("已切换模型：" + item.name + "（" + item.route_key + "）");
}

void TuiApp::RefreshModels() {
    if (isReal()) {
        requestCatalog();
        showToast("正在刷新模型目录…");
        return;
    }
    rebuildDerived();
    showToast("模型目录已刷新（mock）");
}

void TuiApp::ApplyModelFilter() {
    model_selected = 0;
    filterModelsRows();
}

void TuiApp::OpenSession(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= session_rows.size()) return;
    const SessionItem item = session_rows[static_cast<std::size_t>(index)];
    if (isReal()) {
        std::string error;
        if (!backend_->openSession(item.id, false, false, &error)) {
            showToast("打开会话失败：" + error);
            return;
        }
        expanded_ids_.clear();
        expanded_subagent_ids_.clear();
        show_subagent = false;
        subagent_rows.clear();
        subagent_title.clear();
        show_sessions = false;
        refreshRealState();
        requestCatalog();
        pending_scroll_bottom = true;
        showToast("已打开会话：" + item.title);
        return;
    }
    session_title = item.title;
    session_cwd = item.cwd;
    const std::size_t slash = item.model.find('/');
    if (slash != std::string::npos) {
        session_provider = item.model.substr(0, slash);
        session_model = item.model.substr(slash + 1);
        current_model_key = item.model;
    }
    show_sessions = false;
    showToast("已打开会话：" + item.title + "（mock）");
}

void TuiApp::NewMockSession() {
    if (isReal()) {
        std::string sessionId;
        std::string error;
        const std::string &cwd = session_cwd.empty() ? launch_cwd_ : session_cwd;
        const std::string &model = session_model.empty() ? launch_model_ : session_model;
        const std::string &provider =
            session_provider.empty() ? launch_provider_ : session_provider;
        if (!backend_->createSession(cwd, model, provider, &sessionId, &error)) {
            showToast("新建会话失败：" + error);
            return;
        }
        if (!backend_->openSession(sessionId, false, false, &error)) {
            showToast("打开新会话失败：" + error);
            return;
        }
        expanded_ids_.clear();
        expanded_subagent_ids_.clear();
        show_sessions = false;
        show_subagent = false;
        subagent_rows.clear();
        subagent_title.clear();
        refreshRealState();
        requestCatalog();
        pending_scroll_bottom = true;
        showToast("已新建会话：" + sessionId);
        return;
    }
    show_sessions = false;
    chat_rows.clear();
    queue_items.clear();
    gate_active = false;
    streaming = false;
    live_text.clear();
    live_thinking.clear();
    ++stream_generation;
    session_title = "New session";
    run_status = "idle";
    has_failure = false;
    failure_text.clear();
    showToast("已新建空会话（mock）");
}

void TuiApp::RunPaletteCommand(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= command_rows.size()) return;
    const std::string name = command_rows[static_cast<std::size_t>(index)].name;
    show_palette = false;
    command_filter.clear();
    executeSlashCommand("/" + name);
}

void TuiApp::CompleteSlash(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= slash_rows.size()) return;
    draft = "/" + slash_rows[static_cast<std::size_t>(index)].name + " ";
    ++draft_epoch;
}

void TuiApp::executeSlashCommand(const std::string &input) {
    if (input.empty() || input[0] != '/') return;
    const std::size_t space = input.find(' ');
    const std::string name =
        toLower(space == std::string::npos ? input.substr(1) : input.substr(1, space - 1));
    const std::string arg = space == std::string::npos ? std::string() : input.substr(space + 1);
    if (isReal()) {
        executeSlashReal(name, arg);
        return;
    }
    auto commandNameValid = [&](const std::vector<std::string> &allowed) {
        return std::ranges::find(allowed, name) != allowed.end();
    };
    if (name == "model") {
        model_filter = arg;
        model_selected = 0;
        show_model_picker = true;
        rebuildDerived();
        return;
    }
    if (name == "effort") {
        static const std::vector<std::string> allowed = {"off", "low", "medium", "high", "max"};
        if (!commandNameValid(allowed)) {
            showToast("用法：/effort off|low|medium|high|max");
            return;
        }
        session_effort = arg;
        showToast("effort 已设置为 " + arg);
        return;
    }
    if (name == "access") {
        static const std::vector<std::string> allowed = {"full", "sandbox"};
        if (!commandNameValid(allowed)) {
            showToast("用法：/access full|sandbox");
            return;
        }
        showToast("accessMode 已设置为 " + arg);
        return;
    }
    if (name == "approval") {
        static const std::vector<std::string> allowed = {"auto", "ask"};
        if (!commandNameValid(allowed)) {
            showToast("用法：/approval auto|ask");
            return;
        }
        showToast("approvalMode 已设置为 " + arg);
        return;
    }
    if (name == "compact") {
        chat_rows.push_back(makeRow("compact-" + std::to_string(++row_seq), "compaction",
                                    "compaction", "── compressed ── · 会话摘要已更新（原型）"));
        showToast("已开始压缩上下文（mock）");
        scrollTranscriptToBottom();
        return;
    }
    if (name == "rename") {
        if (arg.empty()) {
            showToast("用法：/rename <title>");
            return;
        }
        session_title = arg;
        showToast("会话已重命名为：" + arg);
        return;
    }
    if (name == "export") {
        const std::string format = arg == "jsonl" ? "jsonl" : "md";
        showToast("已导出 thinking-export-s1." + format + "（原型示意）");
        return;
    }
    if (name == "fork") {
        chat_rows.push_back(
            makeRow("fork-" + std::to_string(++row_seq), "system", "system",
                    "已 fork 会话" + (arg.empty() ? "" : "（at " + arg + "）") + "（原型 mock）"));
        showToast("已创建 fork 会话（mock）");
        scrollTranscriptToBottom();
        return;
    }
    if (name == "login") {
        OpenLogin();
        return;
    }
    if (name == "new") {
        NewMockSession();
        return;
    }
    if (name == "sessions") {
        OpenSessions();
        return;
    }
    if (name == "inspect") {
        OpenInspect();
        return;
    }
    if (name == "help") {
        OpenHelp();
        return;
    }
    if (name == "sidebar") {
        ToggleSidebar();
        return;
    }
    if (name == "quit" || name == "exit") {
        if (on_quit) on_quit();
        return;
    }
    showToast("未知命令：/" + name);
}

void TuiApp::LoginPickProvider(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= login_providers.size()) return;
    login_selected = index;
    login_provider_id = login_providers[static_cast<std::size_t>(index)].id;
    login_provider_label_value = login_providers[static_cast<std::size_t>(index)].label;
    refreshLoginProviders();
}

void TuiApp::LoginStartSelected() {
    if (login_providers.empty()) return;
    if (isReal()) {
        if (login_provider_id.empty()) {
            login_provider_id = login_providers.front().id;
            login_provider_label_value = login_providers.front().label;
        }
        if (!invokeAsync("login_select",
                         thinking::kernel::objectOf({{"provider", Json(login_provider_id)}}))) {
            showToast("发起登录失败：host 不可用");
            return;
        }
        login_api_key_open = false;
        showToast("正在发起登录…");
        return;
    }
    setLoginKind(2);
    login_user_code = "WXYZ-4821";
    login_uri = "https://opencode.ai/auth/device?code=WXYZ-4821";
    login_copied = false;
    login_api_key_open = false;
}

void TuiApp::LoginToggleApiKey() {
    login_api_key_open = !login_api_key_open;
    login_api_key.clear();
}

void TuiApp::LoginRefreshForm() {
    if (isReal()) {
        OpenLogin();
        return;
    }
    login_providers = {
        LoginProviderRow{"opencode-go", "OpenCode Go", "已登录 · dev@example.com @ personal", ""},
        LoginProviderRow{"opencode", "OpenCode Zen", "未登录", ""},
        LoginProviderRow{"anthropic", "Anthropic", "已登录 · key ****3f2a", ""},
        LoginProviderRow{"openai", "OpenAI", "未登录", ""},
        LoginProviderRow{"google", "Google Gemini", "未登录", ""},
    };
    login_selected = 0;
    login_provider_id = login_providers[0].id;
    login_provider_label_value = login_providers[0].label;
    refreshLoginProviders();
    showToast("登录 provider 列表已刷新（mock）");
}

void TuiApp::LoginSubmitApiKey() {
    if (login_api_key.empty()) {
        showToast("API Key 不能为空");
        return;
    }
    if (isReal()) {
        std::string provider = login_provider_id;
        if (provider.empty() && !login_providers.empty()) provider = login_providers.front().id;
        if (provider.empty()) {
            showToast("未选择 provider");
            return;
        }
        const bool ok = invokeAsync(
            "login_api_key", thinking::kernel::objectOf(
                                 {{"provider", Json(provider)}, {"apiKey", Json(login_api_key)}}));
        login_api_key.clear();
        login_api_key_open = false;
        if (!ok) showToast("保存 API Key 失败：host 不可用");
        return;
    }
    login_api_key.clear();
    login_api_key_open = false;
    login_account = "dev@example.com @ personal（API Key 登录）";
    setLoginKind(3);
    showToast("API Key 已保存（原型，不落盘、不记录）");
}

void TuiApp::LoginCancelApiKey() {
    login_api_key_open = false;
    login_api_key.clear();
}

void TuiApp::LoginCopyCode() {
    if (login_user_code.empty()) return;
    SetClipboard(login_user_code);
    login_copied = true;
    showToast("已复制验证码 " + login_user_code + "（OSC 52）");
}

void TuiApp::LoginOpenUri() { showToast("打开登录链接：" + login_uri); }

void TuiApp::LoginCancel() {
    if (isReal()) {
        (void)backend_->cancelActiveInvoke(backend_->session_id, "login_select");
        CloseLogin();
        showToast("已取消 OpenCode 登录");
        return;
    }
    setLoginKind(5);
    showToast("已取消 OpenCode 登录（mock）");
}

void TuiApp::LoginRetry() {
    if (isReal()) {
        std::string provider = login_provider_id;
        if (provider.empty() && !login_providers.empty()) provider = login_providers.front().id;
        if (provider.empty()) {
            OpenLogin();
            return;
        }
        if (!invokeAsync("login_select",
                         thinking::kernel::objectOf({{"provider", Json(provider)}}))) {
            showToast("重试登录失败：host 不可用");
            return;
        }
        showToast("正在重新发起登录…");
        return;
    }
    setLoginKind(1);
    login_selected = 0;
    login_provider_id = login_providers.empty() ? "" : login_providers[0].id;
    login_provider_label_value = login_providers.empty() ? "" : login_providers[0].label;
    refreshLoginProviders();
}

void TuiApp::handleComposerEnter() {
    // 输入框中按 Enter：把当前 draft 发送（draft 已由 textarea 双向绑定）。
    SubmitComposer();
}

void TuiApp::handleLeaderKey(rtxui::Event::Keyboard key) {
    const std::uint32_t cp = key.codepoint();
    const char ch =
        cp < 128 ? static_cast<char>(std::tolower(static_cast<unsigned char>(cp))) : '\0';
    switch (ch) {
        case 'm':
            OpenModels();
            break;
        case 'l':
            OpenSessions();
            break;
        case 'n':
            NewMockSession();
            break;
        case 'i':
            OpenInspect();
            break;
        case 'b':
            ToggleSidebar();
            break;
        case 'p':
            OpenPalette();
            break;
        case 'q':
            if (on_quit) on_quit();
            break;
        case '?':
            OpenHelp();
            break;
        default:
            showToast("未知 leader 键：Ctrl+X " + std::string(1, ch));
            break;
    }
}

bool TuiApp::handleModalKey(rtxui::Event event, rtxui::Event::Keyboard key) {
    if (show_help) {
        if (event == rtxui::Event::Escape() || event == rtxui::Event::Return() ||
            key.codepoint() == 'q') {
            CloseHelp();
            return true;
        }
        return true;
    }
    if (login_visible) {
        if (login_api_key_open) {
            if (event == rtxui::Event::Escape()) {
                LoginCancelApiKey();
                return true;
            }
            if (event == rtxui::Event::Return()) {
                LoginSubmitApiKey();
                return true;
            }
            return false;  // 交给 input 处理输入
        }
        if (loginIsForm()) {
            if (event == rtxui::Event::Escape()) {
                CloseLogin();
                return true;
            }
            if (event == rtxui::Event::ArrowUp() || key.codepoint() == 'k') {
                changeLoginSelection(-1);
                return true;
            }
            if (event == rtxui::Event::ArrowDown() || key.codepoint() == 'j') {
                changeLoginSelection(1);
                return true;
            }
            if (event == rtxui::Event::Return()) {
                LoginStartSelected();
                return true;
            }
            if (key.codepoint() == 'a') {
                LoginToggleApiKey();
                return true;
            }
            if (key.codepoint() == 'r') {
                LoginRefreshForm();
                return true;
            }
            return true;
        }
        if (loginIsCode()) {
            if (event == rtxui::Event::Escape()) {
                LoginCancel();
                return true;
            }
            if (key.codepoint() == 'c') {
                LoginCopyCode();
                return true;
            }
            if (key.codepoint() == 'o') {
                LoginOpenUri();
                return true;
            }
            if (event == rtxui::Event::Return()) {
                if (!isReal()) {
                    login_account = "dev@example.com @ personal";
                    login_copied = false;
                    setLoginKind(3);
                    showToast("OpenCode 登录成功（mock）");
                }
                return true;
            }
            return true;
        }
        if (event == rtxui::Event::Escape()) {
            CloseLogin();
            return true;
        }
        if (event == rtxui::Event::Return()) {
            if (loginIsSuccess() || loginIsCancelled()) {
                CloseLogin();
            } else {
                LoginRetry();
            }
            return true;
        }
        if (key.codepoint() == 'r') {
            LoginRetry();
            return true;
        }
        return true;
    }
    if (show_model_picker) {
        if (event == rtxui::Event::Escape()) {
            CloseModels();
            return true;
        }
        if (event == rtxui::Event::ArrowUp() || event == rtxui::Event::CtrlP()) {
            changeModelByKey(-1);
            return true;
        }
        if (event == rtxui::Event::ArrowDown() || event == rtxui::Event::CtrlN()) {
            changeModelByKey(1);
            return true;
        }
        if (event == rtxui::Event::Return()) {
            PickModel(model_selected);
            return true;
        }
        if (event == rtxui::Event::CtrlR()) {
            RefreshModels();
            return true;
        }
        return false;
    }
    if (show_sessions) {
        if (event == rtxui::Event::Escape()) {
            CloseSessions();
            return true;
        }
        if (event == rtxui::Event::ArrowUp() || event == rtxui::Event::CtrlP()) {
            changeSessionByKey(-1);
            return true;
        }
        if (event == rtxui::Event::ArrowDown() || event == rtxui::Event::CtrlN()) {
            changeSessionByKey(1);
            return true;
        }
        if (event == rtxui::Event::Return()) {
            OpenSession(session_selected);
            return true;
        }
        return false;
    }
    if (show_palette) {
        if (event == rtxui::Event::Escape()) {
            ClosePalette();
            return true;
        }
        if (event == rtxui::Event::ArrowUp() || event == rtxui::Event::CtrlP()) {
            changeCommandByKey(-1);
            return true;
        }
        if (event == rtxui::Event::ArrowDown() || event == rtxui::Event::CtrlN()) {
            changeCommandByKey(1);
            return true;
        }
        if (event == rtxui::Event::Return()) {
            RunPaletteCommand(command_selected);
            return true;
        }
        return false;
    }
    if (show_inspect) {
        if (event == rtxui::Event::Escape()) {
            CloseInspect();
            return true;
        }
        if (key.codepoint() >= '1' && key.codepoint() <= '4') {
            SetInspectTab(static_cast<int>(key.codepoint() - '1'));
            return true;
        }
        return true;
    }
    if (show_subagent) {
        if (event == rtxui::Event::Escape()) {
            CloseSubagent();
            return true;
        }
        if (event == rtxui::Event::PageUp()) {
            QueryElement("#subagent-transcript")
                .SetScrollY(std::max(0, QueryElement("#subagent-transcript").scroll_y() - 6));
            return true;
        }
        if (event == rtxui::Event::PageDown()) {
            QueryElement("#subagent-transcript")
                .SetScrollY(QueryElement("#subagent-transcript").scroll_y() + 6);
            return true;
        }
        return true;
    }
    return false;
}

bool TuiApp::handleGlobalKey(rtxui::Event event, rtxui::Event::Keyboard key) {
    if (gate_active) {
        if (event == rtxui::Event::CtrlC()) {
            AbortRun();
            return true;
        }
        if (key.codepoint() == 'y' || key.codepoint() == 'Y' || event == rtxui::Event::Return()) {
            ApproveGate();
            return true;
        }
        if (key.codepoint() == 'n' || key.codepoint() == 'N' || event == rtxui::Event::Escape()) {
            DenyGate();
            return true;
        }
        return true;
    }
    if (event == rtxui::Event::CtrlC()) {
        if (streaming || gate_active) {
            AbortRun();
        } else if (!draft.empty()) {
            draft.clear();
            ++draft_epoch;
        } else if (on_quit) {
            on_quit();
        }
        return true;
    }
    if (event == rtxui::Event::Escape()) {
        if (leader_pending) {
            leader_pending = false;
            return true;
        }
        if (streaming) {
            AbortRun();
            return true;
        }
        if (!draft.empty()) {
            draft.clear();
            ++draft_epoch;
            return true;
        }
        return true;  // 不让裸 Esc 退出 Screen::Loop
    }
    if (event == rtxui::Event::F1()) {
        OpenHelp();
        return true;
    }
    if (event == rtxui::Event::CtrlP()) {
        OpenPalette();
        return true;
    }
    if (event == rtxui::Event::CtrlO()) {
        OpenSessions();
        return true;
    }
    if (event == rtxui::Event::CtrlB()) {
        ToggleSidebar();
        return true;
    }
    if (event == rtxui::Event::CtrlX()) {
        leader_pending = true;
        showToast("leader: m 模型 · l 会话 · n 新建 · i 检查 · b 侧栏 · p 命令面板 · q 退出");
        return true;
    }
    if (leader_pending) {
        leader_pending = false;
        handleLeaderKey(key);
        return true;
    }
    if (event == rtxui::Event::CtrlG()) {
        const std::string text = draft;
        if (!text.empty()) {
            draft.clear();
            ++draft_epoch;
            history_index = -1;
            prompt_history.push_back(text);
            if (isReal()) {
                const bool busy =
                    backend_->wake_active || run_status == "running" || run_status == "waiting";
                if (!busy) {
                    showToast("当前没有运行中的回合可 steer");
                    return true;
                }
                std::string error;
                if (!submitHost("sendInput",
                                thinking::kernel::objectOf({{"session", Json(backend_->session_id)},
                                                            {"text", Json(text)},
                                                            {"mode", Json("steer")}}),
                                nullptr, &error)) {
                    showToast("steer 失败：" + error);
                }
                return true;
            }
            if (streaming) {
                queueInput("steer", text);
            } else {
                chat_rows.push_back(makeRow("u-" + std::to_string(++row_seq), "user", "you", text));
                startMockStream(text);
            }
        }
        return true;
    }
    if (event == rtxui::Event::PageUp()) {
        if (isReal() && backend_->has_before && QueryElement("#transcript").scroll_y() <= 0) {
            LoadEarlier();
            return true;
        }
        scrollTranscriptBy(-8);
        return true;
    }
    if (event == rtxui::Event::PageDown()) {
        scrollTranscriptBy(8);
        return true;
    }
    if (event == rtxui::Event::Tab()) {
        if (!slash_rows.empty()) {
            CompleteSlash(0);
            return true;
        }
        return false;
    }
    if (event == rtxui::Event::Return()) {
        if (key.modifier().shift() || key.modifier().ctrl() || key.modifier().alt()) {
            return false;  // 允许 textarea 插入换行（终端支持时）
        }
        if (!composerActive()) return true;
        handleComposerEnter();
        return true;
    }
    if (event == rtxui::Event::ArrowUp()) {
        if (composerActive() && draft.empty() && !prompt_history.empty()) {
            if (history_index < 0) history_stash.clear();
            const int maxIndex = static_cast<int>(prompt_history.size()) - 1;
            history_index = std::min(maxIndex, history_index + 1);
            draft = prompt_history[static_cast<std::size_t>(maxIndex - history_index)];
            ++draft_epoch;
            return true;
        }
        return false;
    }
    if (event == rtxui::Event::ArrowDown()) {
        if (composerActive() && history_index >= 0) {
            history_index -= 1;
            if (history_index < 0) {
                draft = history_stash;
            } else {
                const int maxIndex = static_cast<int>(prompt_history.size()) - 1;
                draft = prompt_history[static_cast<std::size_t>(maxIndex - history_index)];
            }
            ++draft_epoch;
            return true;
        }
        return false;
    }
    return false;
}

bool TuiApp::OnEvent(rtxui::Event event) {
    if (event.is<rtxui::Event::Resized>()) {
        auto resized = event.get<rtxui::Event::Resized>();
        (void)resized;
        return Component<TuiApp>::OnEvent(event);
    }
    if (!event.is<rtxui::Event::Keyboard>()) {
        return Component<TuiApp>::OnEvent(event);
    }
    const rtxui::Event::Keyboard key = event.get<rtxui::Event::Keyboard>();
    if (key.from_paste() || key.motion() == rtxui::Event::Keyboard::Released) {
        return Component<TuiApp>::OnEvent(event);
    }
    if (handleModalKey(event, key)) return true;
    if (handleGlobalKey(event, key)) return true;
    return Component<TuiApp>::OnEvent(event);
}

void TuiApp::closeAllDemos() {
    show_help = false;
    show_model_picker = false;
    show_sessions = false;
    show_palette = false;
    show_inspect = false;
    show_subagent = false;
    login_visible = false;
    gate_active = false;
    streaming = false;
    live_text.clear();
    live_thinking.clear();
    ++stream_generation;
    run_status = "idle";
}

void TuiApp::applyDemoState(const std::string &name) {
    closeAllDemos();
    pending_scroll_bottom = true;
    if (name == "chat") {
        return;
    }
    if (name == "approval") {
        gate_active = true;
        gate_tool = "Bash";
        gate_args = "{\"command\":\"npm test -- --runInBand\",\"timeoutMs\":120000}";
        gate_key = "b3f1c9a2d4e8";
        run_status = "waiting";
        return;
    }
    if (name == "model") {
        show_model_picker = true;
        model_filter.clear();
        model_selected = 0;
        rebuildDerived();
        return;
    }
    if (name == "sessions") {
        show_sessions = true;
        session_filter.clear();
        session_selected = 0;
        rebuildDerived();
        return;
    }
    if (name == "login") {
        OpenLogin();
        return;
    }
    if (name == "login-code") {
        OpenLogin();
        LoginStartSelected();
        return;
    }
    if (name == "inspect") {
        OpenInspect();
        return;
    }
    if (name == "help") {
        OpenHelp();
        return;
    }
    if (name == "subagent") {
        show_subagent = true;
        return;
    }
    if (name == "uncertain") {
        ChatRow row = makeRow(
            "u-1", "uncertain", "effect_uncertain",
            "工具执行中途崩溃，结果不确定：Bash `npm run build` 的 intent 已提交但结果未落盘。",
            "⚠", "key t-13-0:run:2 · class atMostOnce", "", false, true);
        chat_rows.push_back(std::move(row));
        pending_scroll_bottom = true;
        return;
    }
    if (name == "empty") {
        chat_rows.clear();
        return;
    }
    if (name == "streaming") {
        streaming = true;
        run_status = "running";
        live_thinking = "Checking the retry policy against the existing tests…";
        live_text = "I'll add a bounded retry helper to the fetch client, starting with a small ";
        pending_scroll_bottom = true;
        return;
    }
    if (name == "palette") {
        OpenPalette();
        return;
    }
    if (name == "queue") {
        streaming = true;
        run_status = "running";
        live_thinking = "Thinking about the request…";
        live_text = "I'm updating the retry tests and checking edge cases for 429 responses";
        queueInput("follow_up", "Also add a test for Retry-After rounding.");
        queueInput("steer", "Keep the existing public API unchanged.");
        pending_scroll_bottom = true;
        return;
    }
    // 未知 demo 名字保持默认 chat。
}

}  // namespace thinking::tui
