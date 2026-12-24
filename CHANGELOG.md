# Changelog

## Unreleased — 2026-12-24

- **存储膨胀治理（参照 pi-durable 语义，未发布直接替换格式）**：
  - 移除 `MigratorRegistry`/迁移测试/fixture 与旧格式兼容逻辑；仅保留单一当前存储格式。
  - 新增内容寻址 `blobs/<hash>`：大字符串/大容器透明外置为 `{"$blob","$size"}` 引用并去重；日志/快照/状态解码校验 hash，缺失 fail-closed；checkpoint 后按 snapshot 引用 GC 无效 blob。
  - `doc` 写盘自动 diff 为 `doc_patch`（字段级增量），`fold` 直接应用；避免每次完整 75 KB `live` 文档进入日志。
  - task-scoped effect journal：任务 `done`/`failed` 迁移退休该任务全部 `<taskId>:*` effect；活跃任务保留重放/uncertain 语义。
  - `snap-*` checkpoint 保留最新 1 份；达到提交/字节阈值时写 snapshot+`base.json`、清理旧日志段与旧快照；`LogReader` 支持 baseSeq 跳过/清理旧段；只读仍零写入。
  - `ctx.emit` UI 事件改为瞬态 Host 事件，不再写 `event:*` transcript custom entry；事件测试改为经 `Host::poll` 观测。
  - 新增 `kernel_storage_optimization_test` 覆盖 blob 去重/GC、doc delta、effect 退休、checkpoint 日志回收；更新相关事件/快照回归与文档。
- **修复大状态会话启动慢与发送后反应延迟**：
  - Host runtime 线程不再空闲每 10ms 全量泵（此前反复解码数 MB 日志/快照并占用命令锁）；改为提交唤醒 + 最近 `sleeping.until` 定时 + 50ms 低频指纹兜底，外部直接写入仍可被发现。
  - `SessionStore` 增加以文件 fingerprint（日志段/快照/header 的 size+mtime）校验的会话缓存：只读/重复打开（启动 `listSessions`+`openView`、pump peek、invoke 等）命中缓存时共享已加载状态；可写会话在提交后发布新状态；每次只读打开用前后指纹一致才入缓存，避免并发写入时旧状态绑定新指纹。可写打开命中缓存时复用已有提交/状态并跳过 10MB 日志重解析与 6MB 快照重解码。
  - 修复超过 8MiB 日志后 `bytesThreshold` 每次尾部提交都重写整份快照的问题：阈值仅用于无有效快照时建底，后续由间隔提交刷新。
  - `composeEffectiveState` 无父链时返回 `nullopt` 复用自身状态（原按值返回整份 5MB effects 状态拷贝）；`jsonToJs` 直接递归构造 QuickJS 值，跳过 canonical 文本序列化 + `JS_ParseJSON`；`parseString` 批量拷贝普通字符段；`CommitBuilder` 暴露最后提交以维护缓存提交列表；`LogWriter` 共享提交列表避免整段 ops 复制。
  - 新增 `kernel_snapshot_test` 的 bytes 阈值不重写回归与 `SessionStore` 缓存一致性（外部写入失效、可写命中发布、再次外部写入）回归。
- **制品拆分与宿主提供 QuickJS-ng（v0.1.x 消费面调整）**：
  - 三块制品：`thinking-kernel`（仅 xxHash，`src/export/*` 编入内核；`find_package(thinking-kernel CONFIG)`）、`thinking-runtime`（`find_package(thinking-runtime CONFIG)`，目标 `thinking::runtime`/`thinking::textfile`/`thinking::c`）、`thinking-extensions`（`share/thinking/extensions` 预构建 `manifest.json` + 每扩展一个 JS 文件；消费方零 Bun）。安装/导出拆为 `thinking-kernel` / `thinking-runtime` / `thinking-extensions` 组件，`THINKING_INSTALL` 顶层默认 ON、被消费默认 OFF。
  - QuickJS-ng 改为**宿主提供唯一一份**：runtime 接受 `QuickJS::qjs`（或 `qjs`、`THINKING_QUICKJS_TARGET`）target，不在被消费时 FetchContent；顶层独立构建（CLI/demo/测试）默认 `THINKING_QUICKJS_BOOTSTRAP=ON` 固定 URL+SHA256 自举 v0.18.0。安装树不再打包 `libqjs`/`thinking_qjs`；`thinking-runtimeConfig` 检查宿主 target。
  - 运行时自包含：主 prelude 与 codemode 沙箱 prelude 经 `cmake/EmbedText.cmake` 生成头文件编译期嵌入二进制，不再读源码树路径。
  - 新增 `THINKING_BUILD_RUNTIME`（OFF 仅内核）、`THINKING_BUILD_C_API`、`THINKING_EXTENSIONS_PREBUILT_DIR`；`SQLite3::SQLite3` 导入目标改善安装导出可重定位性；消费冒烟覆盖 kernel/runtime/C ABI 与宿主提供 QuickJS 的 `find_package`/FetchContent 两种模式，并验证不安装 `libqjs`。
- **`max_tokens` 对齐 pi-durable 口径**：新增 `extensions/max_tokens.ts` 的 `clampMaxTokensToContext`（输入估算 + `max(4096, 15% input)` 安全余量；小窗口回退固定 4096 余量；无窗口不裁剪）；generation 以 `x.generation.llm.maxTokens` > `agent.maxOutputTokens` > 路由 `maxTokens` > 默认 `16384` 取基准后按上下文窗口收敛；compaction 也解析 OpenCode 路由/凭证、按 wire 渲染摘要请求（不再写死 4096 或 Anthropic 形状），并以同一预算口径下发 `max_tokens`。新增 `tests/max_tokens.test.ts` 与 `runtime_opencode_integration_test` 的 `opencode.compact.*` 回归。
- **内建扩展/任务版本统一为 `0.1.0`**：所有内建扩展定义与任务创建（generation/tool/compact/subagent/mcp-dynamic 等）版本从 `1.0.0` 改为 `0.1.0`，后续按扩展独立演进版本；manifest/bundle 文件名变为 `*-0.1.0.js`，测试与规格同步。
- **`src/tui/` 更名为 `src/demo/`**：定位为参考/演示 TUI（非本仓生产级应用）；CMake/include/测试/文档路径同步，二进制名 `thinking_tui` 保留。
- **修复长回答被截断（模型 `max_tokens` 固定 1024）**：`ModelRoute` 增加并透传 `maxTokens`（OpenCode 目录 `limit.output` → catalog route/cache → generation）；generation 请求体 `max_tokens` 按 `x.generation.llm.maxTokens` > `agent.maxOutputTokens` > `route.maxTokens` > 默认 `16384` 解析（recipe bodyHash 仍覆盖实际请求体）。`runtime_recipe_bytes_test`/`catalog.test`/`runtime_opencode_integration_test` 更新断言（catalog 路由请求 `max_tokens=8192`）。
- **多会话管理增强**：`listSessions.updatedAt` 改为最后 commit ts（原为 createdAt），TUI 默认恢复最近活跃会话、会话列表按最近活跃倒序；新增 `--new` / `--session ID` 启动参数；TUI `/new` 继承当前会话 cwd/model/provider；`tui_host_test` 新增多会话启动/排序/继承模型回归。
- **修复 generation 多轮工具后误报 `no_model`**：`request -> tools`、`tools -> prepare`（无待执行工具）以及队列 `follow_up -> prepare` 的 yield 均补写目标 phase 的 `checkpoint.effectBase = ctx.nextEffectOrdinal(target)`。此前这些转换保留上一 phase 的 effectBase，第二轮工具后的 `prepare` 会复用首轮 `prepare` 的 journal 键（如 `prepare:4` 原为 AGENTS 文本读取结果被当作 catalog 内容读取），路由解析失败得到空 `url`，触发 `runFailure:no_model`。新增 `runtime_opencode_integration_test` 的 `opencode.toolloop.*` 回归（opencode-go 路由 + 两轮 Ls 工具 + 第三轮正常文本，验证三请求/no_run_failure/两 tool_result）。
- **TUI 正式接线 Host/视图协议**（`src/demo/`，ADR 0024 后续）：
  - `thinking_tui` 默认链接 `thinking_runtime`：`TuiBackend` 持有 `thinking::Host` + sessions-root OS 建议锁（`flock`/`LockFileEx`，锁文件记录真实 PID）；启动选择最近会话或 `createSession` + `openView`，UI 线程经 `PostDelayedTask` 每 33ms 轮询 `Host::poll` 并归约 `view.commit/live.patch/live.close/wake/task.changed/event/error`（`live` 文档离开 running/waiting 才清 partial；approval gate 映射 `waiting`）。
  - 真实命令接线：`sendInput`（prompt/steer/follow_up）、`approval`、`abort`、`setModel/setEffort/setAccess`、`rename`、`compact`、`fork`、`export`（写会话 cwd 文件）、`openView/loadEarlier/closeView`、`listSessions/createSession`、`invoke login*/catalog`；slash 命令与弹层全部走真实 Host。`event:login` 驱动六态登录卡，`event:models` 填充模型目录，`usage`/`live.contextTokens` 更新状态栏。
  - 慢 `invoke`（目录/登录设备流）在 FIFO 工作线程执行，避免冻结 UI；`cancelActiveInvoke` 通过 Host abort-cancel 标志取消在飞流程，shutdown 先取消/join 再关 Host。runtime 为 invoke 的 `ctx.emit` 增加即时事件钩子（`onEvent`）：登录 `code` 在等待设备流期间立即到达 UI，提交后按 `eventScanSeq` 跳过重复；普通任务事件仍随提交发出。
  - 视觉按用户批准调整：移除 user/assistant 文字标签、assistant 去除左侧竖线；会话/模型/命令过滤后选择索引收敛；`/export` 参数校验与路径修复；修复启动早于 Screen 时轮询定时器被 RTXUI 丢弃的问题（`Digest` 启动轮询）。
  - 新增 `tests/tui_host_test.cpp`（ctest `tui_host`：锁/PID、双实例冲突、真实 slash/视图文档、条目渲染、登录即时事件/取消不挂起、builtins+mock SSE 流式→审批→允许完成）；`tui_prototype` 保留 `--demo` UI 回归；文档 `docs/spec/tui.md`、`docs/tui-prototype.md`、README/architecture/runtime/testing 更新。
- **评审第二轮修复（ADR 0023）**：活动会话延迟命令回执统一带 `deferred:true` 且不再伪造 `inboxId`/`taskId`；`drainPending` 失败转 `error` 事件（`command`/`commandId`）；`StepCtx.nextEffectOrdinal(phase?)` 精确给出下一 effect ordinal，generation 移除 `effectBase +32` 启发式；`todo_write` 已知条目保留原 title 与 pi-harness 对齐；补充 `runtime_inbox`/`runtime_js`/`runtime_coding` 回归与规格/ADR 0023 文档。
- **TUI 选型切换（ADR 0024）**：删除旧 `tui/`（Bun + Ink）与 `tests/tui/`；`package.json` 移除 Ink/React/marked/cli-highlight；新增 `src/demo/` C++23 + RTXUI 可交互原型（顶部状态栏/转录/流式纯文本/工具卡/审批卡/队列/侧栏 Todo/模型与会话列表/命令面板/帮助/检查面板/子代理只读/登录卡/toast；键盘+鼠标）与 `tui_prototype` 测试；RTXUI v0.1.5 经 FetchContent 引入（仅 `THINKING_BUILD_TUI`）；当日用户批准原型后完成正式 Host/视图协议接线（见上条）。规格见 `docs/spec/tui.md`，原型/快照见 `docs/tui-prototype.md`。

## v0.1.0 — 2026-12-24

首个可发布版本：C++23 + QuickJS 的 durable agent kernel（S1–S5 全部完成）。

### Added
- **内核（S1–S2）**：追加式提交日志/group commit/fsync/尾部撕裂容忍/快照/只读打开/迁移框架；确定性 `fold` 与 `stateHash`；任务状态机、确定性调度器、所有权树与 abort；effect journal（`pure/idempotent/atMostOnce` 与本征不确定）；typed signal/审批 key；recipe 校验与 `activeTranscript` 投影；视图窗口/分页/gap/resume；fork 父链合并与视图性质。
- **运行时（S3）**：Host 线程泵与命令/事件通道；QuickJS 池与确定性 step 上下文（虚拟时钟/种子随机/内存与栈限额/超时/GC 断言）；`engine:*` 模块桥；effect providers（fs/textfile hashline、process、net curl multi、crypto、granted SQLite、llm-stream 三 wire）；ExecutionWorld 围栏；C ABI 共享库 `libthinking_c`；`thinking_cli`；最小 TUI。
- **扩展与 agent 行为（S4）**：esbuild 扩展打包与注册表/热更新；generation（流式、工具循环、重试/错误分类/401 刷新、overflow 压缩、steering/follow_up、maxTurns）；tool/approvals 审批 gate；coding 工具套件（Read/Write/Edit hashline/Bash/Ls/Grep/Glob/read-image/todo）；compaction（阈值/microcompact/摘要/双熔断）；九段提示/AGENTS/skills；reminders（预算/doom）；subagent（fresh/history_seeded/background、子会话与 abort 级联）；codemode 沙箱（嵌套工具 journal/replay/取消/spill）；MCP stdio/HTTP 动态工具；structured-output/title/usage/warming；providers-opencode 登录/目录/路由鉴权/401 强刷/用量。
- **完整 TUI（T4.14）**：Stream Markdown 全部件（表格/嵌套列表/任务列表/引用/代码高亮/未闭合围栏/稳定块 memo/节流）、登录卡（六态、OSC52/OSC8）、审批卡/uncertain 卡、队列面板、检查面板（tasks/docs/recipe/子代理）、子代理只读页签、slash 命令补全与全部命令、帮助覆盖层。
- **端到端与混沌回归（T4.15）**：mock SSE 多轮（Read/Edit→审批→steer→compaction→continue）；真实 `SIGKILL` 后重启续跑（generation/tool/approval-wait/subagent/codemode）；`runFailure` 枚举回归；fixture 会话；sanitizer 全绿（ASan/UBSan/TSan）。
- **导出（T5.1）**：确定性 Markdown 转录与 JSONL schema v1；host `export`、CLI `--out`、TUI `/export`。
- **Fork 与多会话（T5.2）**：`forkSession`（父链只读前缀、深度上限 16、`parent_missing`）；跨父链窗口/分页；`rename`/`archive`/`listSessions` 过滤归档；并发视图性质测试。
- **消费封装（T5.3）**：`cmake --install`、`find_package(thinking CONFIG)`（`thinking::kernel/runtime/textfile/c`）、内建 bundle 安装到 `share/thinking/extensions`、`docs/consumption.md`、独立 `consumption_smoke`（含 C ABI）。
- **跨端与 CI（T5.4）**：Windows 分支（process CreateProcess/cmd+taskkill、BCrypt CNG、WSAStartup、IO/lock/jsonl/MCP Windows 走位）、完整 `vcpkg.json` 依赖、GitHub Actions 三端 + 6 sanitizer legs、`ci/check.sh`。
- **文档（T5.5）**：`docs/architecture.md`、`docs/extension-guide.md`、`docs/consumption.md`、`docs/adr/` 索引、更新 README/NOTICE/CHANGELOG，计划标注 v0.1 定稿。

### Verification
- macOS Debug：`ctest` 75/75 全绿（含 `consumption_smoke`），`bun test` 84/84，`bun run typecheck`、边界守卫、`lint-cpp` 全绿。
- macOS ASan：`ctest` 74/74 全绿（sanitizer 构建跳过消费冒烟）。
- T4.15 阶段 ASan/UBSan/TSan 71/71 全绿；T5.4 CI 配置覆盖 macOS/Ubuntu sanitizer 与三端构建。
