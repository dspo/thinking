# TUI 规格（Bun + Ink，单进程）

实现位置：`tui/`（TS/React）、`package.json`、`docs/plan.md` §6。对应 plan S3（最小）/S4（完整）。

## 1. 形态与加载

- `tui/` 是 Bun + Ink（React 19）应用；**单进程**：Bun 进程经 `bun:ffi` 加载 `libthinking_c`（C ABI，`runtime.md` §3），Ink UI、C++ 内核/运行时、QuickJS 扩展共处同一 OS 进程。
- 不做 socket/HTTP/WS；C ABI 的 `submit`/`poll` 是唯一通道。
- 轮询：`setInterval(poll, 16–33ms)`（对齐 D10 ≤20Hz live 合帧）；事件入本地 store；空闲时可降频到 50ms；所有 UI 更新由事件驱动。
- 启动参数：`bun tui/src/main.ts [--sessions-root DIR] [--lib PATH] [--model M] [--provider P] [--cwd DIR]`；`THINKING_LIB` 指定共享库路径（默认同目录/构建目录查找 `libthinking_c.{dylib,so,dll}`）。
- **单实例锁**：同一 `sessionsRoot` 只允许一个 TUI 进程（`<sessionsRoot>/.thinking-tui.lock`，写 PID；已存活持有者则 fail-closed 并提示 PID，陈旧锁自动清理）。Host runtime 线程会 pump root 下全部会话，多 TUI 共享 root 会互相抢占任务、混用各进程启动时加载的扩展版本并丢失对方事件。
- 构建（可选单文件）：`bun build tui/src/main.ts --compile --outfile dist/thinking_tui`（原生库嵌入能力 S3 spike 验证；不可行则同目录随附）。
- 依赖（MIT）：`ink`、`react`、`marked`、`cli-highlight`（+ 可选 `ink-text-input`? 自行用 `useInput` 实现 composer 以控 IME/多行）。

## 2. 状态模型

- `store`：持有 `viewId`、`cursor`、窗口条目（不可变 entry 列表 + before/gap 标记）、`docs`（meta/agent/live/inbox/usage/approvals/prompt）、`tasks` 列表、按 `view.commit` 事件更新；`live.patch` 只更新 `livePartial`（按 `runId/target` 键，不写 entry）；收到 commit 时清理对应 partial。
- 启动流程：`listSessions` → 有会话打开最近一个（`openView`），无则显示新建引导（`createSession {cwd: process.cwd()}`）。
- 命令发送：`submit({id, cmd, ...})`；响应/事件分派：`view.commit`/`live.patch`/`wake`/`event` 更新 store 或触发 toast/弹层。

## 3. 屏幕与布局

顶部：状态栏（会话标题、model/effort、run 状态 `live.status`、上下文 tokens、cache 命中率（usage cacheRead/(cacheRead+input+cacheWrite)）、wake `active/at`、`?` 帮助）。
主体（按视图切换）：
1. **会话列表**：`listSessions`；j/k 选择、Enter 打开、n 新建、r 重命名、d 删除(归档待后续)、e 导出、f fork、q 退出。
2. **对话**（默认）：
   - `<Static>` 渲染已提交条目（窗口 + `before` 时顶部「↑ 加载更早」项；`loadEarlier` 结果前插）；条目渲染器：user 气泡、assistant（Markdown 流式渲染）、思考块（折叠/展开）、tool_use/tool_result 工具卡（参数摘要、输出折叠、is_error 红色）、compaction 分隔（`── compressed ──`+摘要折叠）、context_edit（标注）、custom 事件（隐藏；仅 `effect_uncertain` 显卡片）、`effect_uncertain` 卡（重试/跳过 prompt，按 §5 协议发信号/决定）。
   - 动态区（`<Box>` 固定底部）：正在流式的 assistant 草稿（从 `livePartial` 渲染 stream Markdown）、队列/计划节（仅显示 `state=="queued"` 项，无排队则隐藏）、runFailure 错误提示（`live.runFailure` + `resilience.lastError`）、审批卡或登录卡（若 `live.pendingGate` / login 事件活跃）、Composer、状态提示。
   - 滚动：Ink 无内建滚动，用「窗口偏移」状态 + PageUp/PageDown/Ctrl+U/Ctrl+D 调整当前对话视口（历史在 `<Static>` 中的显示通过切换 `window`/重开视图实现；v1 以 `loadEarlier` 追加 + 最大 200 条内存，超出丢最旧）。
3. **子代理**（子会话只读页签）：`openView` 子会话（只读）渲染转录（隐藏 composer/审批），Esc 返回。
4. **检查面板**（`Tab` 或 `/inspect`）：任务图（tasks 列表：状态/phase/waitingOn/owner/attempt）、文档（live/inbox/usage/approvals/prompt/textfile 摘要）、recipe（最近 recipe 的 sections/tools/hash/bytesHash）、事件日志。
5. **登录卡**（模态/底部卡，opencode）：由 `event:login` 驱动 `LoginViewModel`（`extensions/providers/opencode/login_ui.ts`）：
   - `form`：provider 列表（label + 状态「未登录 / 已登录（email @ org）」；j/k 选择，Enter 发起 device flow → `invoke {command:"login_select", args:{provider}}`；`a` 展开 API Key 输入（Enter 提交 → `invoke {command:"login_api_key", args:{provider, apiKey}}`；Esc 收起）；`r` 刷新表单（`invoke login`）。
   - `code`：大号 userCode、验证链接（`o` 打开浏览器（通过宿主打印/剪贴板提示；TUI 用 OSC 8 链接或显示 URL）、`c` 复制验证码（用 OSC 52 剪贴板转义或系统 pbcopy？v1 用 OSC 52 写入终端剪贴板；失败提示手动复制）、`Esc` 取消 → `invoke login_cancel`）。
   - `success`：显示 email @ org，任意键关闭；`error`：错误文本 + `r` 重试（回到 form/重新 select）；`cancelled`/`expired`：提示 + 重试或关闭。
   - 不把 token 写进任何 TUI 状态/日志（`LoginViewModel` 只存非敏感字段；API Key 输入值提交后即清）。
6. **导出/会话管理**：`/export [md|jsonl]` 调 `export` 命令，把内容写入当前目录 `thinking-export-<session>-<ts>.md|jsonl` 并提示路径。

## 4. Composer 与命令

- 输入：多行文本（Enter 发送；Shift+Enter 换行； Esc 取消/失焦；Ctrl+C 空输入退出、运行中发 `abort`）。输入用 Ink `useInput` + 自绘 buffer（支持中文/粘贴；光标移动 Home/End/←/→；历史 ↑/↓）。
- 发送模式：默认 `prompt`；busy（`live.status=="running"` 或 `wake.active`）时发送按钮变为模式选择：`Enter`=queue(follow_up? 约定：busy 时 Enter = steer? 参照旧 pitch：Enter 排队（follow_up）、Ctrl+Enter 引导（steer）、Esc/Ctrl+C 打断（abort）)。固定为：busy 时 `Enter`=follow_up，`Ctrl+G`=steer，`Ctrl+C`=abort；空闲时 `Enter`=prompt。
- Slash 命令（输入以 `/` 开头且尚未有空格时弹出补全）：`/model [name]`（无参数打开模型选择面板：目录来自 `event:models`，支持输入筛选、↑/↓ 选择、Enter 切换、Ctrl+R 刷新；已加载目录时 `/model <routeKey|唯一 id/name>` 直接切换，多匹配则预填筛选打开面板）、`/effort <off|low|medium|high|max>`、`/compact [instructions]`、`/access <full|sandbox>` / `/approval <auto|ask>`、`/fork [entryId]`、`/rename <title>`、`/export [md|jsonl]`、`/login`（登录卡）、`/new`、`/sessions`、`/inspect`、`/quit`、`/help`。
- 快捷键：Tab/Shift+Tab 切 pane；? 帮助覆盖层；Esc 关闭弹层；Ctrl+L 清屏重绘。

## 5. 审批 / 提问 / effect_uncertain 交互

- 审批卡（`live.pendingGate` 存在时置顶于 Composer 上方）：显示工具名 + 参数摘要 + digest key 短码；`y/Enter`=allow、`n/Esc`=deny → `approval {session, key, decision}`。
- `effect_uncertain` 卡（assistant/tool 转录中的 uncertain 结果）：`r` 重试（host 命令 `retryUncertain` 由扩展定义；v0.1：重新发起工具调用由模型决策——卡片仅展示文本，用户可发消息指导）、`s` 跳过。若扩展 `onUncertain:"ask"` 已经把结果交给模型，卡片仅作高亮展示。
- 登录/进度 toast：底部一行 2s 自动消失（`event` 通知）。

## 6. Stream Markdown 渲染（必做）

- 解析：`marked.lexer(text, {gfm:true})` 每次收到新 partial（节流 ≤30 次/秒或每 50ms）重解析当前未提交草稿；已提交条目按 entryId 缓存渲染结果（不可变）。
- 支持节点（`docs/plan.md` §6 必做清单）：heading（#~###### 用颜色/粗体/下划线表层级）、paragraph、strong/em/del、inline code（背景色）、fenced code（`cli-highlight`/highlight.js 语言识别→ANSI 颜色；**未闭合围栏**按 code block 渲染并持续追加；未知语言按纯文本）、有序/无序/**嵌套**列表、任务列表 `[x]/[ ]`（✓/☐）、blockquote（│ 前缀+灰色）、link（文本+URL 灰显；OSC 8 可点）、hr（───）、table（边框对齐，按列宽计算，超宽截断/换行列）、br。
- 流式体验：稳定块（已完整段落/代码块）用 memo 缓存；尾部未闭合块增量重渲染；不整屏闪烁（Ink 的 diff 渲染 + 稳定 key）；长代码块只渲染视口内行。
- 数学/ Mermaid 降级：`$$…$$` 原样/简单 unicode 文本，```mermaid 代码块按 text 高亮显示（后续增强）。

## 7. 验收（本机可手测）

- `bun test` 中 TUI 相关纯逻辑单测：store 归约（view.commit/live.patch 应用）、Markdown token→Ink 组件快照（不依赖终端）、LoginViewModel 接入事件流。
- 手工：启动 → 新建会话 → 发消息（模拟/真实 provider）看到流式 Markdown（标题、列表、表格、代码高亮）→ 触发审批卡 y/n → `/compact` → `/export` 写文件 → 子代理只读打开 → 登录卡 form→code→success。
- 无终端环境用 `tests/tui/*.test.ts` 的 store/渲染纯函数验收；不要求 CI 跑真实 Ink 终端。
