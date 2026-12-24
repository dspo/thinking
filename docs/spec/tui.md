# TUI 参考/演示客户端规格（C++23 + RTXUI，单进程）

> 定位：`src/demo/` 是随仓的参考/演示 TUI（用于验证视图协议与 Host 通道），**不是本仓的生产级交付物**；保留 `thinking_tui` 二进制与 `--demo` 快照用于回归。

实现位置：`src/demo/`（`main.cpp`、`app.h/.cpp`、`model.h`、`backend.h/.cpp`、`instance_lock.h/.cpp`、`json_util.h`）、`tests/tui_prototype_test.cpp`、`tests/tui_host_test.cpp`、`docs/plan.md` §6 / D8、ADR 0024。
2026-12-24 用户裁决：删除原 `tui/`（Bun + Ink）实现，改用 [RTXUI](https://github.com/ArthurSonzogni/RTXUI) 实现 TUI（原目录 `src/tui/` 已更名为 `src/demo/`，定位为参考/演示客户端而非本仓生产级应用）；原型经用户批准后**已完成真实 Host / 视图协议接线**（默认模式），`--demo` 仅保留用于 UI 冒烟/快照。

## 0. 当前阶段

- 原 `tui/`（TS/React/Ink）与 `tests/tui/` 已删除；`package.json` 移除 `ink`/`react`/`marked`/`cli-highlight`/`@types/react`。Bun 仅保留用于扩展构建与 TS 测试。
- `thinking_tui` 默认启动**真实模式**：持有 sessions-root 单实例锁，同进程链接 `thinking_runtime`，经 `thinking::Host` 的 `submit`/`poll` 消费真实会话日志/视图协议、执行真实扩展与模型流；视觉/键位沿用已批准原型。
- `--demo <state>` 仍使用 mock 数据与本地定时器，不读写真实会话，仅用于 headless 文字快照与 UI 回归（`tests/tui_prototype_test.cpp`、`docs/tui-prototype.md`）。
- 正式接线验证：`tests/tui_host_test.cpp`（ctest `tui_host`）覆盖单实例锁冲突、真实会话 slash 命令/视图提交、真实条目渲染、登录事件即时流/取消、真实流式文本→工具审批→允许→完成（builtins + mock SSE）。

## 1. 形态与加载

- `src/demo/` 是 **C++23 + RTXUI** 应用：`thinking_tui` 可执行文件，单进程；RTXUI 经 CMake FetchContent 固定 **v0.1.5**（MIT）引入，仅在 `THINKING_BUILD_TUI=ON`（顶层默认 ON，被库消费时 OFF）构建。
- 同一 OS 进程内链接 `thinking_runtime`：
  - **UI 线程**：`rtxui::Screen::Loop()`；只有 UI 线程修改 RTXUI 组件状态。UI 线程在 `Digest()` 中经 `rtxui::PostDelayedTask` 每 33ms 驱动一次 `Host::poll(128, 0)` 并归约事件；不跨线程改组件。
  - **Host runtime 线程**：`thinking::Host` 自带后台泵；TUI 通过 `Host::submit` 发 JSON 命令、`Host::poll` 拉事件。
  - **异步 invoke 工作线程**：`TuiBackend` 的专用线程按 FIFO 执行 `invoke` 命令（模型目录/登录设备流可能阻塞同步 JS step），避免冻结 UI 与渲染；完成失败（非取消）投递 `error` 事件到 UI。`TuiApp` 对 `login`/`login_select`/`login_api_key`/`catalog` 均走该队列。
  - **取消**：`cancelActiveInvoke(session, command?)` 从队列剔除尚未开始的匹配 invoke；若目标正在执行，则起控制线程提交 `abort` 命令——`Host::submit(abort)` 在等待 `commandMutex` 前先置 abort-cancel 标志，使在飞 JS step（含 `ctx.sleep`/net fetch）及时退出；`shutdown` 先取消在飞 invoke、join 工作线程与控制线程，再 `Host::shutdown`。
  - 不监听端口、不用 HTTP/WebSocket；与 CLI/C ABI 共用同一套 JSON 命令/事件协议（`docs/spec/runtime.md` §4）。
- **即时事件**：`invoke` 命令的 JS step 内 `ctx.emit` 经 runtime 的 `onEvent` 钩子立即推入 Host 事件队列（step 尚未提交时客户端即可收到），提交后 `eventScanSeq` 跳过重复扫描，避免同一事件发两次（登录设备流在 `login_select` 等待授权期间即可先显示 code）。普通任务 step 的事件仍在提交后经 `emitAfterCommit` 发出。
- 业务/状态机全部在内核/运行时/扩展；TUI 只渲染视图 + 发送命令，不重复实现 agent 逻辑。
- 单实例锁：同一 `sessionsRoot` 只允许一个 TUI 进程；POSIX `flock`/Windows `LockFileEx` 非阻塞独占，锁文件 `<sessionsRoot>/.thinking-tui.lock` 记录 `{pid,startedAt}`（真实进程 PID）供错误提示；进程退出/崩溃由 OS 释放，不做 stale-lock unlink（避免 TOCTOU）。
- CLI 参数：
  `thinking_tui [--sessions-root DIR] [--cwd DIR] [--model M] [--provider P] [--extensions-dir DIR] [--builtins-manifest PATH] [--session ID | --new] [--demo STATE]`
  - `--sessions-root` 默认 `$THINKING_SESSIONS_ROOT` 或 `~/.local/share/thinking/sessions`；`--cwd` 默认当前目录；`--model` 为路由键（如 `opencode-go/glm-5.2`）。
  - 多会话启动：默认打开**最近活跃**会话（`listSessions.updatedAt` = 最后一次 commit ts，而非创建时间）；`--session ID` 打开指定会话；`--new` 强制新建会话（与 `--session` 互斥）。
  - `--extensions-dir`/`--builtins-manifest` 透传 `HostOptions`（调试/测试/打包注入）；默认由 runtime 使用构建/安装的内建 manifest。
  - 启动失败（锁冲突、`Host::create` 失败、会话创建/打开失败）打印 `thinking_tui: <error>` 到 stderr 并以退出码 2 结束。
  - 保留 `--demo` 供 UI 冒烟/截图；生产路径不使用 mock 数据。凭证按 CLI 约定从环境/`~/.pi` 注入，库不拥有密钥存储。v0.1 不要求 stream Markdown：助手与流式输出按纯文本（保留换行/缩进 `white-space: pre-wrap`）显示。

## 2. 屏幕与布局（对齐 opencode TUI 的视觉语言）

全屏（`Screen::SetInline(false)`）、深色主题、单屏三区：

1. **顶部状态栏（1 行）**：`◆ thinking` 品牌、会话标题（窄屏省略号）、右侧模型 pill（`provider/model`，点击打开模型选择）、`ctx 42.3k / 128k`、运行状态 `idle/running/waiting`（running 带脉动动画）、侧栏开关 `▤`、`?` 帮助。
2. **主区**（左，flex 1）：
   - **对话转录**（唯一滚动区 `#transcript`，`overflow-y: scroll`，隐藏滚动条）：已提交条目按顺序渲染；空会话显示 logo/标题/提示（What should we build? + 键位提示）。顶部有 `↑ 加载更早`（`view.before` 存在时显示，点击或顶部 PageUp 调用 `loadEarlier`）。
   - **条目类型**：user（青色左重边+底色，不显示 "you" 文字标签）、assistant（仅以缩进/正文样式区分，**无左侧竖线、无 "assistant" 文字标签**）、thinking（紫色左线，显示 `thinking` 标签，可折叠，meta 可显示耗时）、tool/tool_error（显示工具名/徽标/参数摘要，可点击展开编号行/参数/输出/exit code；错误红色）、compaction（`── compressed ──` + 摘要可折叠）、system、effect_uncertain（黄色圆角卡 + `↻ retry` / `→ skip` 按钮，显示 `effect_uncertain` 标签）、custom 事件（隐藏，仅 uncertain 暴露）。
   - **流式区**（fixed bottom of transcript）：live assistant 草稿 `● streaming`，可选 `✻ thinking` 行，stream text + `▍` 光标；不要求 Markdown 解析/高亮。
   - **固定底部区**（从上到下，均为稳定 DOM 容器，空时用 `display:none` 隐藏，**避免在 composer 前用 `<if>` 插入/删除节点**——RTXUI 的 DOM 路径状态恢复会导致输入框绑定异常）：
     - failure strip（`live.runFailure` + `resilience.lastError`，`no_model` 提示 `/login` + `/model`）；
     - queue panel（`inbox.state=="queued"` 项 + kind `follow_up`/`steer`）；
     - approval card（`live.pendingGate` 存在时显示工具名、摘要、digest 短码、参数 JSON pre、允许/拒绝按钮与快捷键提示；gate pending 时状态栏显示 `waiting`）；
     - slash 候选面板（输入 `/` 且未空格时列出匹配命令，可点击/Tab 补全）；
     - composer（`<textarea autofocus>`，圆角边框，聚焦时高亮；非激活时显示禁用占位，弹层关闭后通过重建 `composerActive` 条件分支恢复 autofocus）与底部 hint 行（左：当前模式提示；右：`Ctrl+P 面板 · F1 帮助`）。
3. **右侧栏**（宽 34，`@media (max-width: 96)` 自动隐藏，`Ctrl+B`/`/sidebar` 可切）：会话标题/cwd、会话信息（model/effort/status/context/cache）、Todo（☑/◐/☐ 点击切换状态，真实模式展示 `todo` 文档并由模型/工具维护）、Tasks（名称/状态，含子代理只读入口）、底部真实模式显示 `Thinking · runtime session`（`--demo` 显示 `RTXUI prototype · mock data`）。
4. **模态弹层**（RTXUI `<dialog>`，内容宽度 78，Esc 关闭）：
   - **模型选择**：筛选输入（autofocus）、滚动列表（当前模型 ●/选中高亮/无凭证 dim）、`↑/↓` 选择、`Enter` 切换（真实模式 `setModel {provider, model:routeKey}`）、`Ctrl+R` 刷新（真实模式 `invoke catalog`）、Esc 关闭；空目录/失败提示。
   - **会话列表**：按最近活跃倒序显示，筛选输入、标题/cwd/model/更新时间、选中高亮（过滤后选择索引自动收敛）、`↑/↓`、`Enter` 打开（真实模式 `openView` 该会话）、新建按钮（真实模式 `createSession` + `openView`，继承当前会话 cwd/model/provider）、Esc 关闭。
   - **命令面板（Ctrl+P）**：筛选输入 + 命令列表（名称/说明），Enter 执行。
   - **帮助（F1 / `/help`）**：键位/命令表，可滚动，Esc/Enter 关闭。
   - **检查面板（Ctrl+X i / `/inspect`）**：4 个标签（任务/文档/Recipe/事件）+ 可滚动列表；消费视图 `tasks`/`docs`/`prompt`/最近 Host 事件（含 `view.commit`/`live.patch`/`event`/`error` 摘要）。
   - **子代理只读**：标题 + 只读转录滚动区；Esc 返回父会话；真实模式用 `openView {session:child, readOnly:true, asSubagent:true}` 为子会话建立独立只读 view，事件按 viewId/session 路由，关闭时 `closeView`。入口来自 `subagent` 任务 checkpoint/result 或 `live.tools[].childSession`。
   - **登录卡**（`/login`）：真实模式由 `invoke login/login_select/login_api_key` 与 `event:login` 驱动（`form` provider 列表、`code` 大号验证码 + URI + 复制/打开/取消、`success` 账户、`error`/`cancelled`/`expired` 重试/关闭）；API Key 输入 `type="password"` 且提交后立即清空，不落 UI 状态/日志；取消在飞设备流走 `cancelActiveInvoke`（关闭卡片并忽略迟到事件）；`expired` 事件即使卡片关闭也会打开提示重登。`--demo` 保留本地模拟状态供快照。
5. **Toast**：RTXUI `<toast>` 右上角，2.4s 自动关闭，用于复制验证码/审批结果/命令回执/错误提示。

## 3. 键位与交互（原型与生产一致）

| 键位 | 行为 |
|---|---|
| `Enter` | 空闲发送 `prompt`；运行中 `follow_up` 入队；审批卡允许；弹层中确认/选择 |
| `Shift+Enter`（终端支持时） | 输入框换行；粘贴多行保留换行 |
| `Ctrl+G` | 运行中发送 `steer` |
| `Esc` | 关闭弹层/退出 API Key 输入/拒绝审批/取消登录/运行中 abort/清空非空 draft；不直接退出应用 |
| `Ctrl+C` | 运行中 abort；非空 draft 清空；空 draft 退出应用 |
| `Ctrl+P` | 命令面板（模糊筛选命令） |
| `Ctrl+O` | 会话列表 |
| `Ctrl+B` | 切换右侧栏 |
| `Ctrl+X` | leader 前缀：`m` 模型 · `l` 会话 · `n` 新建 · `i` 检查面板 · `b` 侧栏 · `p` 命令面板 · `q` 退出 · `?` 帮助 |
| `F1` / `/help` | 帮助 |
| `Tab` | 输入 `/` 开头时补全 slash 命令；否则 RTXUI 焦点移动 |
| `PageUp` / `PageDown` | 滚动对话转录（每次 8 行）；真实模式顶部 PageUp 触发 `loadEarlier` |
| `↑` / `↓` | composer 为空时翻阅发送历史；弹层中移动选择 |
| 鼠标 | 点击工具卡/thinking 展开折叠；点击 Todo；点击行/按钮/加载更早；滚轮/滚动条滚动（RTXUI 原生） |
| `y`/`Enter` · `n`/`Esc` | 审批卡允许 / 拒绝 |

- 输入历史：`↑/↓` 在 draft 为空时翻阅；程序化清空/回填 draft 时递增 `draft_epoch` 绑定，保证同一输入 burst 内 textarea 值也被刷新。
- 命令（slash 与命令面板同源，真实模式接线）：
  - `/model [name|routeKey]` → 过滤/匹配目录后 `setModel {session, provider, model:routeKey}`；无参数打开模型弹层；
  - `/effort <off|low|medium|high|max>` → `setEffort`；
  - `/compact [instructions]` → `compact`；
  - `/access <full|sandbox>`、`/approval <auto|ask>` → `setAccess {accessMode|approvalMode}`；
  - `/fork [entryId]` → `fork {session, atEntryId?}` 并打开新会话视图；
  - `/rename <title>` → `rename {session, title}`（视图提交更新标题）；
  - `/export [md|jsonl]` → `export`，将内容写入当前会话 cwd 的 `thinking-export-<id>-<UTC>.<ext>` 并 toast 路径；非法参数/写入失败 toast；
  - `/login`、`/new`（`createSession` + `openView`，继承当前会话 cwd/model/provider）、`/sessions`（`listSessions`，最近活跃在前）、`/fork`、`/rename`、`/inspect`、`/help`、`/sidebar`、`/quit`；非法参数就地 toast 提示。
- 真实状态归约（`TuiBackend::applyEvent` + `TuiApp::refreshRealState/buildRowsFromEntries`）：
  - `view.commit`：按 viewId 合并 `entries`（追加/替换 id）、移除 `dropped`、更新 `docs`（对象/数组文档变更）、合并 `tasks`、更新 `before`/`cursor`；`live` 文档转为非 running/waiting 时清空 partial；重建 `chat_rows` 与 checker/inspect；
  - `live.patch`：按 `runId` 维护 `targets`（`partial:<runId>.<idx>.text|thinking` 与 `tools.<callId>.output`）；换 runId 清理旧 partial；文本/思考按 index 拼接为纯文本，工具输出并入可展开工具卡；
  - `live.close`：清空该 run 的 partial（不误清其他文档提交期间的流）；
  - `wake`：更新 busy/status；`task.changed`：更新任务缓存；`event`：`login`/`models` 归约；`error`：toast 并触发刷新；
  - 用量：优先 `live.contextTokens`，否则 `usage` 文档 input+output；`usage.cacheRead/input/cacheWrite` 算缓存命中率；`costMicros` 格式化；模型目录更新后重算 context window。
- 流式状态：发送后进入 running（状态栏脉动、`● streaming` 草稿逐段追加、自动滚底）；完成提交为不可变 assistant 条目；首次工具请求在 ask 模式下触发 approval gate（状态 `waiting`）；`Enter` 排队 `follow_up`、`Ctrl+G` 排队 `steer`，当前轮结束后由 Host 按 FIFO 投递并继续。

## 4. 原型复核状态（`--demo`）

`thinking_tui --demo <state>` 可直达以下画面（`RTXUI_HEADLESS=108x34 RTXUI_STRICT=1` 可文字截图，见 `docs/tui-prototype.md`）：

`chat`（默认）、`empty`、`streaming`、`queue`、`approval`、`uncertain`、`model`、`sessions`、`login`、`login-code`、`inspect`、`help`、`subagent`、`palette`。

原型验证测试：`tests/tui_prototype_test.cpp`（ctest `tui_prototype`）用 `TimelineScreen` 驱动键盘/鼠标，覆盖流式→审批→允许/拒绝、队列 follow_up/steer、abort、slash 命令、模型筛选/切换、命令面板、会话列表、登录卡各状态、检查面板标签、帮助、子代理只读、ctrl+g/c、点击展开工具卡、弹层关闭后 composer 重获焦点、同 burst 输入清空等（mock 数据）。

## 5. 接线实现与验收（已完成）

1. **启动**：解析 CLI 参数/默认 sessions root → 单实例锁 → `HostOptions{sessionsRoot, extensionsDir, builtinsBundlePath}` → `Host::create`；按 `--session` / `--new` / 默认最近活跃（`updatedAt` 取最后 commit ts）打开会话，无会话或 `--new` 则 `createSession {cwd, model?, provider?}` 后 `openView {window:{max:100,min:50}}`；用返回 `viewId/cursor/entries/before/docs/tasks/wake` 初始化 UI 状态；启动目录 `invoke catalog`（异步）。
2. **轮询与重绘**：`Digest()` 首次启动 polls（`PostDelayedTask` 33ms）；每次 `poll(128,0)` 归约事件、按需刷新派生行/检查面板并保持滚动到底；`shutdown` 递增 generation 使旧定时器失效。
3. **命令接线**：`sendInput`（prompt/steer/follow_up）、`abort`、`approval`（allow/deny）、`setModel/setEffort/setAccess`、`rename`、`compact`、`fork`、`export`（写会话 cwd 文件并 toast 路径）、`openView/loadEarlier/closeView`、`createSession`、`listSessions`、`invoke login/login_select/login_api_key/catalog`；延迟命令 `deferred:true` 回执/`error` 事件（带 `commandId`）由 Host 通道处理，UI 后续以视图事件为准；`--demo` 保留对应 mock 命令用于 UI 测试。
4. **登录/取消**：`invoke login**` 在工作线程执行；`ctx.emit` 即时事件让 `code` 在 `login_select` 等待期间先行到达并渲染；成功后 `success/models` 更新；取消在飞流程用 `cancelActiveInvoke(..., "login_select")` 触发 abort-cancel 并关闭卡片；关闭后的迟到 `code/success/error/cancelled` 事件忽略，`expired` 仍可唤起卡片。
5. **测试与门禁**：
   - `tests/tui_host_test.cpp`（ctest `tui_host`）：
     - 单实例锁真实 PID 负载、忙拒绝/释放重获取、`TuiBackend` 双实例冲突；
     - 真实 `TuiApp` 启动 + slash `/rename /effort /access /approval /fork /new /sessions /inspect /model /export` 与视图 commit 文档更新、会话列表/切换、`/new` 继承模型、`--session`/`--new` 多会话选择与最近活跃排序、导出文件；
     - 真实 `loadEarlier`：120 条会话初始窗口 100 条 + 回补全部 120 条/指示隐藏；真实 fixture 条目渲染（user/assistant 无标签、assistant 无左边框、thinking 折叠点击、tool_use+tool_result 合并、uncertain 卡）；
     - mock 登录/目录扩展：`/login` 表单、`/model` 选择并 `setModel` 落盘 agent doc/上下文窗口刷新、API Key 登录提交清空+success、`code` 在阻塞设备流完成前即时到达、success 不被旧事件翻回、取消慢流程且 shutdown 不挂起；
     - builtins + 本地 mock SSE：真实 `sendInput` → `live.patch` 流式纯文本 → 提交 assistant → 第二轮 tool_use → `live.pendingGate` 审批卡 → 允许 → `tool_result` → 最终答复。
   - `tests/tui_prototype_test.cpp`（ctest `tui_prototype`）：`--demo` mock UI/键鼠/弹层回归；
   - `RTXUI_STRICT=1 RTXUI_HEADLESS=... thinking_tui --demo ...` headless 快照；
   - 全量 `ctest`/boundaries/`lint-cpp`/sanitizer 门禁。
6. **已修复的接线期问题**：
   - UI 线程不直接执行慢 `invoke`（否则目录网络/设备流阻塞渲染与取消）；所有 `invoke` 走 FIFO 工作线程；
   - runtime `ctx.emit` 增加 invoke 即时事件钩子，解决登录设备流 single-step 阻塞导致 `code` 事件要到结束后才提交、用户无法看到验证码的问题；
   - `view.commit` 不再无条件清空流式 partial，仅在 `live.close` 或 `live` 文档离开 running/waiting（失败/完成）时清理；
   - approval gate pending 时 `run_status` 映射为 `waiting`（Host live 文档仍为 running）；
   - 会话/模型/命令过滤后选择索引自动收敛（原来非零选中过滤后越界导致 Enter 无响应）；
   - 单实例锁 PID 用真实 OS PID；`--demo` 与真实模式共享 UI 但状态源完全隔离。
