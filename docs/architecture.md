# Thinking 架构定稿（v0.1.0）

> 状态：v0.1.0 定稿（2026-12-24）。本文件是实施完成后的架构入口与索引；冻结语义以 `docs/spec/` 与 `docs/plan.md` §9 决策（D1–D14）为准，任务状态见 `docs/tasks/README.md`，发布记录见 `CHANGELOG.md`。

## 1. 一句话

**会话 = 一条提交日志。内核 = 日志上的确定性状态机与任务树。JS 与 OS 只是可弃求值器与效应执行者。视图是日志的投影。扩展是唯一的能力入口。**

## 2. 分层

```
Surfaces: thinking_cli（C++） · src/demo/（C++23 + RTXUI 单进程参考/演示 TUI，非生产级交付；已接线 thinking_runtime Host/视图协议；--demo 保留 mock 冒烟） · 宿主 C++ API / C ABI
Extensions: TS → esbuild bundle（extensions/dist/*.js + manifest.json），defineExtension 声明任务/工具/命令/sections/wraps/signals
Runtime:  Host（命令/事件/线程）· QuickJS step 池 · llm-stream（Anthropic/OpenAI 两 wire）· effect providers
          （fs/process/net/crypto/granted/mcp）· ExecutionWorld 围栏 · MCP 动态工具 · session 配置注入
Kernel:   log（段/提交/fsync/快照/只读游标/迁移）· fold/SessionState · task 机/调度/所有权/wait/signal
          · effect journal/replay/uncertain · recipe 校验/投影 · view 协议（窗口/分页/gap/resume）· fork 父链
```

- **内核 C++23，零 QuickJS/libuv 依赖**（`thinking_kernel` 仅链接 xxHash）。
- **运行时 C++23 + QuickJS-ng v0.18.0 + libcurl + SQLite3**（QuickJS-ng 由宿主提供唯一 `QuickJS::qjs` target，顶层独立构建时 FetchContent 自举；prelude 编译期嵌入二进制；libuv/simdjson 列入 vcpkg 清单，v0.1 采用 std::thread/poll 与自有 JSON 实现；接口保持可替换）。
- **TUI 单进程**：C++23 + RTXUI `thinking_tui`（ADR 0024；旧 Bun+Ink 已删除）；同进程链接 `thinking_runtime`，UI 线程定时 `Host::poll` 并归约 `view.commit/live.patch/wake/event/error`，慢 `invoke` 在后台工作线程 `Host::submit` 以免冻结渲染；OS 建议锁保证同一 sessions-root 单实例；不监听端口/不用 WebSocket。
- **导出/消费**：`src/export/` 纯函数导出 Markdown/JSONL（编入 `thinking::kernel`）；三块制品 `thinking-kernel` / `thinking-runtime` / `thinking-extensions`；`find_package(thinking-kernel CONFIG)` 导出 `thinking::kernel`，`find_package(thinking-runtime CONFIG)` 导出 `thinking::runtime` / `thinking::textfile` / `thinking::c`，extensions 为 `share/thinking/extensions` 数据资源；详见 `docs/consumption.md`。

## 3. 数据与不变量

- **唯一提交线**：所有状态变更（entry/doc/task/effect/signal/recipe）进入同一原子提交；提交前 `fsync`；尾部撕裂容忍、中间损坏 fail-closed、只读打开零写入。
- **确定性折叠**：`fold(log) → SessionState` 纯函数；快照 ≡ 全量折叠（I1）；ID 确定性派生（`e-<seq>-<i>`、`t-<seq>-<i>`、`r-<seq>-<i>`、`<task>:<phase>:<ordinal>`）。
- **任务即等待**：waiting/sleeping 是已提交 phase；调度器确定性（创建序 + locks/owner/waitingOn）；`wakeState` 纯派生；abort 自底向上（任务树 + 父链子会话）。
- **效应分类**：`pure`/`idempotent`/`atMostOnce`；atMostOnce 先 intent 后执行，崩溃未决 → 一等 `effect_uncertain`（不自动重试；`onUncertain ask|retry|skip`）。
- **Recipe 与 I4**：每次模型请求写不可变 recipe（sections/tools/deltas/cacheBreakpoints/bytesHash）；渲染字节 `xxh3_64` 与 `bodyHash` 校验；所有重试/恢复/compaction/fork 场景回归。
- **视图临时层**：`live.patch` 不落盘，≤20Hz 合帧，提交前 flush；提交边界成为不可变 entry。
- **只读纯净（I6）**：openReadOnly/openView/export 零写盘；fork 父链仅只读打开；归档只写自身 meta 并中止任务树。
- **数据即迁移（I7）**：`header.format` 版本化 + `MigratorRegistry` 链；未知版本/未知 op fail-closed；v0 fixture 迁移测试。

七条不变量（I1–I7）的验收矩阵见 `docs/spec/testing.md` §2/§4，已全部勾选通过。

## 4. 内核模块（`src/kernel/`）

| 路径 | 职责 |
|---|---|
| `common/` | canonical JSON、xxhash、`std::expected` 错误、ID/uuidv7、原子 IO、混沌 kill 点 |
| `log/` | `header.json` + `commits-NNNNNN.log` marker 帧 + 分类记录（entries 仅追加；tasks/docs/journals/misc tail 可回收）、blob CAS、crc 校验、group commit 批处理/fsync 开关、可变状态快照 + entriesHash 校验与选择、只读打开 |
| `state/` | `SessionState`、纯 `fold`、`apply`、序列化/stateHash、doc/entry 校验 |
| `commit/` | op 词汇校验、提交构建器、`fork.cpp`（新会话 meta+parent/forkedFrom，上限 16） |
| `task/` | 状态迁移/CAS、调度器（ready 排序/locks/time）、所有权与 abort、step outcome 应用 |
| `effect/` | EffectJournal（命中/intent→result/uncertain 分支） |
| `signal/` | latest-wins 信号、审批 key digest、SHA-256 回落实现 |
| `recipe/` | recipe 校验 + `activeTranscript` 投影（parent 链/compaction/reset/context_edit） |
| `view/` | 窗口/分页（`pagination.cpp` 的 loadEarlier/fillGap）、`resume`/`commitEvent`、父链合并（`projection_parent_chain.cpp`） |

## 5. 运行时模块（`src/runtime/`）

| 路径 | 职责 |
|---|---|
| `boundary/` | FFI/边界收口（C 字符串复制/释放） |
| `host/` | Host 线程泵、命令分派（含 `invoke`/`export`/`fork`/`archive`）、事件扫描（event/view.commit/wake；invoke 的 `ctx.emit` 即时事件钩子）、执行引擎（JS step、tool 桥、codemode、subagent） |
| `js/` | QuickJS 池/step 上下文、确定性 prelude（虚拟时钟/种子随机）、bundle 加载与注册表、模块桥 `engine:*`、codemode 沙箱 |
| `effect/` | Provider 接口/ExecutionWorld 围栏、fs/process/net/crypto/granted providers |
| `llm/` | curl multi 传输、SSE 解析、Anthropic Messages / OpenAI Chat Completions / Responses 三 wire 与错误分类 |
| `mcp/` | 会话级 MCP 配置发现、stdio JSON-RPC 子进程组、HTTP JSON-RPC、动态工具注入 |
| `crypto/` | macOS CommonCrypto / Windows CNG / 其它内核 SHA-256 回落 + CSPRNG |
| `textfile/` | hashline 文本文件读写套件（Tag/Patch/EditPatch/SnapshotStore/fs_ops/JSONL 原子 IO） |
| `export/` (in `src/export/`) | Markdown 转录与 JSONL schema v1 导出 |

## 6. 内建扩展与 Agent 行为

`extensions/builtin.json` 锁定顺序（13 个 bundle，v0.1 实现含）：`generation`（九段提示/精确工具 delta/recipe 渲染/重试/401/overflow/steering/follow_up/maxTurns）、`tool`（wrap 链/审批等待）、`coding`（Read/Write/Edit hashline/Bash/Ls/Grep/Glob/read-image/todo 虚拟句柄）、`codemode` + `spill`（沙箱/子 journal/replay/不确定/大输出落盘）、`subagent`（dispatch fresh/history_seeded/background + 子会话 + abort 级联）、`approvals`（digest gate/auto/ask）、`compaction`（阈值/microcompact/摘要/熔断）、`reminders`（预算/doom/turn/去重）、`instructions`（AGENTS*.md/project_context）、`skills`、`mcp`、`providers-opencode`（登录/目录缓存/路由鉴权/401 强刷/用量）、`misc`（title/usage/structured-output/warming）。每个扩展的冻结行为见 `docs/spec/extensions.md`，实现期决策见 `docs/adr/`。

## 7. 宿主协议与接口

- **C++**：`include/thinking/{version,host,session,export,c_api}.h` + 内核公开头（`include/kernel`）。
- **Host JSON 命令**：`createSession/listSessions/openView/loadEarlier/fillGap/resume/closeView/sendInput/approval/abort/setModel/setEffort/setAccess/setModel/rename/compact/invoke/export/fork/archive/applyRegistry/shutdown`。
- **事件**：`view.commit`（含 session）、`live.patch`/`live.close`、`wake`、`task.changed`、`event`（扩展 emit 透传）、`error`。
- **C ABI**：`thinking_version/thinking_free/thinking_host_new/thinking_host_free/thinking_host_submit/thinking_host_poll/thinking_host_query`。
- **CLI**：`thinking_cli [--sessions-root DIR] new|list|show|fold|view|prompt|watch|export [--out]|fork|rename|archive|host|version`。
- **TUI**：`thinking_tui [--sessions-root DIR] [--cwd DIR] [--model M] [--provider P] [--extensions-dir DIR] [--builtins-manifest PATH] [--demo STATE]`（默认真实 Host/视图协议；`--demo` 为 mock UI 快照；详见 `docs/spec/tui.md`、`docs/tui-prototype.md`）。

## 8. 文档索引

| 文档 | 内容 |
|---|---|
| `docs/plan.md` | 计划书（v0.1 定稿）：公理、目标分层、阶段退出条件、决策 D1–D14、吸收清单 |
| `docs/architecture.md`（本文） | 完成态架构总览与索引 |
| `docs/spec/README.md` | 冻结规格索引/通用约定/现状 |
| `docs/spec/{log,kernel,runtime,extensions,tui,testing}.md` | 日志、内核、运行时、扩展、TUI、测试验收规格 |
| `docs/consumption.md` | 库消费指南（安装/`find_package`/`FetchContent`/C ABI/注入项/版本） |
| `docs/extension-guide.md` | 扩展作者指南（API/打包/加载/示例/测试） |
| `docs/adr/README.md` | 决策记录索引（D1–D14 + ADR 0001–0021） |
| `docs/tasks/` | 任务卡（S1–S5，全部勾选） |
| `docs/handoff/S1..S5.md` | 各阶段实施 handoff 摘要 |
| `docs/spec/testing.md` | 门禁命令、七条不变量测法、S1–S5 验收清单（全部勾选） |
