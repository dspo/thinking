# TUI 规格（C++23 + RTXUI，单进程）

实现位置：`src/tui/`、`tests/tui_prototype_test.cpp`、`docs/plan.md` §6 / D8、ADR 0024。
2026-12-24 用户裁决：删除原 `tui/`（Bun + Ink）实现，改用 [RTXUI](https://github.com/ArthurSonzogni/RTXUI) 重新实现生产级 TUI Agent；**先交付可交互原型，经用户批准后再接线真实 Host/视图协议**。

## 0. 当前阶段

- 原 `tui/`（TS/React/Ink）与 `tests/tui/` 已删除；`package.json` 移除 `ink`/`react`/`marked`/`cli-highlight`/`@types/react`。Bun 仅保留用于扩展构建与 TS 测试。
- 已交付**可交互原型** `thinking_tui`（RTXUI HTML/CSS 组件 + mock 数据 + 本地定时器模拟流式/审批/队列/登录），用于用户过目 UI 与交互；当前只链接 `rtxui::rtxui`，尚未接 Host。
- 原型复核文档与文字截图：`docs/tui-prototype.md`。
- 批准后接线真实功能（见 §5）；接线不改变已批准的视觉/键位结构，只替换状态来源与命令出口。

## 1. 形态与加载（目标态）

- `src/tui/` 是 **C++23 + RTXUI** 应用：`thinking_tui` 可执行文件，单进程；RTXUI 经 CMake FetchContent 固定 **v0.1.5**（MIT）引入，仅在 `THINKING_BUILD_TUI=ON`（顶层默认 ON，被库消费时 OFF）构建。
- 接线后同一 OS 进程内链接 `thinking_runtime`：
  - **UI 线程**：`rtxui::Screen::Loop()`；只有 UI 线程修改 RTXUI 组件状态。
  - **Host runtime 线程**：`thinking::Host` 自带后台线程；TUI 通过 `Host::submit` 发 JSON 命令，通过 `Host::poll` 拉事件；后台 poll 线程/定时器把事件用 `rtxui::PostTask` 投递回 UI 线程（绝不跨线程直接改组件状态）。
  - 不监听端口、不用 HTTP/WebSocket；与 CLI/C ABI 共用同一套 JSON 命令/事件协议（`docs/spec/runtime.md` §4）。
- 业务/状态机全部在内核/运行时/扩展；TUI 只渲染视图 + 发送命令，不重复实现 agent 逻辑。
- 单实例锁（接线时启用）：同一 `sessionsRoot` 只允许一个 TUI 进程；实现用 OS 建议锁（POSIX `flock`/Windows `LockFileEx`）替代旧 Bun 版本的 stale-lock unlink，避免 TOCTOU；锁文件 `<sessionsRoot>/.thinking-tui.lock` 记录 PID 供错误提示，进程退出自动释放。
- CLI 参数（接线后）：
  `thinking_tui [--sessions-root DIR] [--cwd DIR] [--model M] [--provider P] [--demo STATE]`
  - `THINKING_LIB` 等 C ABI 路径参数不再需要（直接链接 runtime）；保留 `--demo` 供 UI 冒烟/截图（原型与接线后可共存）。凭证按 CLI 约定从环境/`~/.pi` 注入，库不拥有密钥存储。v0.1 不要求 stream Markdown：助手与流式输出按纯文本（保留换行/缩进 `white-space: pre-wrap`）显示；后续可作为增强加 `<markdown>`。

## 2. 屏幕与布局（对齐 opencode TUI 的视觉语言）

全屏（`Screen::SetInline(false)`）、深色主题、单屏三区：

1. **顶部状态栏（1 行）**：`◆ thinking` 品牌、会话标题（窄屏省略号）、右侧模型 pill（`provider/model`，点击打开模型选择）、`ctx 42.3k / 128k`、运行状态 `idle/running/waiting`（running 带脉动动画）、侧栏开关 `▤`、`?` 帮助。
2. **主区**（左，flex 1）：
   - **对话转录**（唯一滚动区 `#transcript`，`overflow-y: scroll`，隐藏滚动条）：已提交条目按顺序渲染；空会话显示 logo/标题/提示（What should we build? + 键位提示）。
   - **条目类型**：user（青色左重边+底色）、assistant（绿色左线+正文 `pre-wrap`）、thinking（紫色左线，可折叠，meta 显示耗时）、tool/tool_error（可点击展开/折叠编号行/参数/输出/exit code；错误红色）、compaction（`── compressed ──` + 摘要可折叠）、system、effect_uncertain（黄色圆角卡 + `↻ retry` / `→ skip` 按钮）、custom 事件（隐藏，仅 uncertain 暴露）。
   - **流式区**（fixed bottom of transcript）：live assistant 草稿 `● streaming`，可选 `✻ thinking` 行，stream text + `▍` 光标；不要求 Markdown 解析/高亮。
   - **固定底部区**（从上到下，均为稳定 DOM 容器，空时用 `display:none` 隐藏，**避免在 composer 前用 `<if>` 插入/删除节点**——RTXUI 的 DOM 路径状态恢复会导致输入框绑定异常）：
     - failure strip（`live.runFailure` + `resilience.lastError`，`no_model` 提示 `/login` + `/model`）；
     - queue panel（`inbox.state=="queued"` 项 + kind `follow_up`/`steer`）；
     - approval card（gate 存在时显示工具名、摘要、digest 短码、参数 JSON pre、允许/拒绝按钮与快捷键提示）；
     - slash 候选面板（输入 `/` 且未空格时列出匹配命令，可点击/Tab 补全）；
     - composer（`<textarea autofocus>`，圆角边框，聚焦时高亮；非激活时显示禁用占位，弹层关闭后通过重建 `composerActive` 条件分支恢复 autofocus）与底部 hint 行（左：当前模式提示；右：`Ctrl+P 面板 · F1 帮助`）。
3. **右侧栏**（宽 34，`@media (max-width: 96)` 自动隐藏，`Ctrl+B`/`/sidebar` 可切）：会话标题/cwd、会话信息（model/effort/status/context/cache）、Todo（☑/◐/☐ 点击切换状态）、Tasks（名称/状态，含子代理只读入口）、底部 `RTXUI prototype · mock data` 标识（接线后改为真实环境标识或移除）。
4. **模态弹层**（RTXUI `<dialog>`，内容宽度 78，Esc 关闭）：
   - **模型选择**：筛选输入（autofocus）、滚动列表（当前模型 ●/选中高亮/无凭证 dim）、`↑/↓` 选择、`Enter` 切换、`Ctrl+R` 刷新、Esc 关闭。
   - **会话列表**：筛选输入、标题/cwd/model/更新时间、选中高亮、`↑/↓`、`Enter` 打开、新建按钮（接线后调用 `createSession`）、Esc 关闭。
   - **命令面板（Ctrl+P）**：筛选输入 + 命令列表（名称/说明），Enter 执行。
   - **帮助（F1 / `/help`）**：键位/命令表，可滚动，Esc/Enter 关闭。
   - **检查面板（Ctrl+X i / `/inspect`）**：4 个标签（任务/文档/Recipe/事件）+ 可滚动列表；接线后消费视图 `tasks`/`docs.prompt`/`live`/最近事件。
   - **子代理只读**：标题 + 只读转录滚动区；Esc 返回父会话（接线后用 `openView {readOnly:true,asSubagent:true}` + 子会话事件路由）。
   - **登录卡**（`/login`，provider 为 mock OpenCode 流程）：`form`（provider 列表 + API Key 入口/刷新）、`code`（大号验证码 + URI + 复制验证码/打开链接/模拟授权完成/取消）、`success`（账户 + email @ org）、`error`/`cancelled`/`expired`（重试/关闭）；API Key 输入 `type="password"` 且提交后立即清空，不落 UI 状态/日志。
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
| `PageUp` / `PageDown` | 滚动对话转录（每次 8 行） |
| `↑` / `↓` | composer 为空时翻阅发送历史；弹层中移动选择 |
| 鼠标 | 点击工具卡/thinking 展开折叠；点击 Todo 切换；点击行/按钮；滚轮/滚动条滚动（RTXUI 原生） |
| `y`/`Enter` · `n`/`Esc` | 审批卡允许 / 拒绝 |

- 输入历史：`↑/↓` 在 draft 为空时翻阅；程序化清空/回填 draft 时递增 `draft_epoch` 绑定，保证同一输入 burst 内 textarea 值也被刷新。
- 命令（slash 与命令面板同源）：`/model [name]`、`/effort <off|low|medium|high|max>`、`/compact [instructions]`、`/access <full|sandbox>`、`/approval <auto|ask>`、`/fork [entryId]`、`/rename <title>`、`/export [md|jsonl]`、`/login`、`/new`、`/sessions`、`/inspect`、`/help`、`/sidebar`、`/quit`；非法参数就地 toast 提示。
- 流式状态：发送后进入 running（状态栏脉动、`● streaming` 草稿逐段追加、自动滚底）；完成提交为不可变 assistant 条目；首次工具请求触发 approval gate（等待态）；`Enter` 排队 `follow_up`、`Ctrl+G` 排队 `steer`，当前轮结束后按 FIFO 投递并继续。

## 4. 原型复核状态（`--demo`）

`thinking_tui --demo <state>` 可直达以下画面（`RTXUI_HEADLESS=108x34 RTXUI_STRICT=1` 可文字截图，见 `docs/tui-prototype.md`）：

`chat`（默认）、`empty`、`streaming`、`queue`、`approval`、`uncertain`、`model`、`sessions`、`login`、`login-code`、`inspect`、`help`、`subagent`、`palette`。

原型验证测试：`tests/tui_prototype_test.cpp`（ctest `tui_prototype`）用 `TimelineScreen` 驱动键盘/鼠标，覆盖流式→审批→允许/拒绝、队列 follow_up/steer、abort、slash 命令、模型筛选/切换、命令面板、会话列表、登录卡各状态、检查面板标签、帮助、子代理只读、ctrl+g/c、点击展开工具卡、弹层关闭后 composer 重获焦点、同 burst 输入清空等。

## 5. 接线计划（用户批准原型后）

1. `thinking_tui` 链接 `thinking_runtime`；启动解析 `--sessions-root/--cwd/--model/--provider`，构造 `HostOptions`（`builtinsBundlePath` 默认构建/安装路径、`extensionsDir`、凭据注入），`Host::create` 失败打印错误并退出 2。
2. 启动：单实例 OS 锁 → `listSessions`（有则 `openView` 最近会话，无则引导新建）；`openView` 结果填充当前 viewId/cursor/entries/docs/tasks/wake；订阅/轮询 `view.commit`、`live.patch/close`、`wake`、`task.changed`、`event`、`error` 归约到 UI 状态（纯函数可单测）。
3. 命令接线：`sendInput`（prompt/steer/follow_up）、`abort`、`approval`、`setModel/setEffort/setAccess`、`rename`、`compact`、`fork`、`export`（写 cwd 文件并 toast 路径）、`login*` invoke、`openView/loadEarlier/fillGap/resume/closeView`、`listSessions`、`createSession`、`archive` 等；延迟命令 `deferred:true` 与 `error` 事件（带 `commandId`）用于回执。
4. 事件/登录归约：`event:login` 驱动登录卡（复用 `extensions/providers/opencode/login_ui.ts` 语义或 C++ 等价状态机）；`event:models` 填模型目录；`opencode_usage`、`title`、`usage` 文档更新状态栏；`live.partial`（`partial:*`/`tools.*.output`）驱动流式纯文本与工具输出；提交后清除对应 partial。
5. 原型 `--demo` 数据保留仅用于 UI 冒烟测试（不读取/伪造 state 写盘），生产路径完全由 Host 驱动；移除 `mock` 标识/时间文案；如发现 Thinking harness 缺陷按 `docs/plan.md` 设计精神修复并补测试。
6. 验收：`tui_prototype` + 新增 Host 接线测试；全量 ctest / sanitizers / boundaries / lint-cpp 绿；手工真实会话：新建→发消息流式→工具/审批→/compact→/export→/fork→登录→模型切换→子代理只读查看。
