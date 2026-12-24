# 验收与测试规格

本文件定义每个阶段（plan S1–S5）必须有的测试与命令，及七条不变量的可执行测法。任何实现 agent 完成子任务后对照本节加测试并跑门禁。

## 1. 门禁命令（每次提交前）

```sh
cmake --build build -j 8
(cd build && ctest --output-on-failure)
bun test
bun run typecheck
python3 script/check-cpp-boundaries.py
script/lint-cpp.sh <变更的 C++ 文件...>
# sanitizer 构建（阶段退出前至少各跑一次）：
cmake -S . -B build-asan -G Ninja -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake -DTHINKING_SANITIZERS=asan
cmake --build build-asan -j 8 && (cd build-asan && ctest --output-on-failure)
# 同理 ubsan / tsan
```

## 2. 七条不变量测法

| # | 不变量 | 测试（放在 `tests/`） | 判据 |
|---|---|---|---|
| I1 | 折叠确定 | `kernel_fold_test`（C++）：随机 op 序列生成器，任意切分/快照点折叠 + `snap` 往返；`canonical(state)` 字节比对 | 全等；`stateHash` 一致 |
| I2 | 提交原子 | `chaos_commit_test`：环境变量/回调在每个提交边界（write 前后/fsync 前后/每字节截断点）kill 进程（子进程 fork 跑 + `_exit(137)`），重开；尾部撕裂测试（截断末尾 1..n 字节、翻 bit） | 总是健康前缀（上一提交或下一提交），无中间态 |
| I3 | 重放安全 | `effect_replay_test` + `chaos_step_test`：pure/idempotent 重跑一致；atMostOnce 在 intent 后 kill → 重开得 `uncertain` 且不再执行（用计数文件/桩验证）；`uncertain` 三种 onUncertain | 计数符合；`uncertain` 结果形状正确 |
| I4 | 字节相等 | `recipe_bytes_test`：mock wire 下构造多轮场景（工具增删/system 变更/compaction/retry/steering/resume/fork/模型切换），每次请求校验 `render(projection, recipe)` 的 `bodyHash == recipe.bodyHash` | 零 mismatch；同 log 重算一致 |
| I5 | 无隐藏状态 | `step_isolation_test`：同一任务连续两次 step 后检查 QuickJS 全局/模块缓存被丢弃（新 context；计数 `JS_FreeRuntime` 后 gc 断言）；随机杀 context 重跑 | 无跨 step JS 状态依赖；无泄漏 |
| I6 | 只读纯净 | `readonly_purity_test`：对 fixture 会话做 `openReadOnly` + `openView` + `export`，比较目录内文件列表/mtime/内容 hash 前后 | 完全不变（含不新建快照/不截断） |
| I7 | 未发布单格式 | `kernel_storage_optimization_test`：blob 去重/GC、文档编码声明与 doc delta、非对象文档幂等重写、分类记录拆分（entries/tasks/docs/journals/markers）、entries.log 仅追加与快照不含 entries、缓存重开段号/截断标志、task effect 退休、checkpoint 回收旧日志 | 通过；不保留旧格式迁移/兼容测试 |

## 3. 混沌/确定性测试基础设施

- `tests/support/chaos.ts` / C++ `Chaos`：子进程运行被测 CLI/测试二进制，注入 `THINKING_CHAOS_KILL_AT=<point>`（points 见 `runtime.md` §7），父进程收集退出码并重开验证；循环 N 次（默认 50）随机点。
- 假时钟：HostOptions `clock` 可注入；`THINKING_VIRTUAL_TIME=1` 使 `ctx.sleep` 不真实等待只推进（测试模式）。真实定时器时序/取消/abort 由 `runtime_js_test` 的 `js.timer.*` 覆盖；流式请求进行中 `submit(steer/abort)` 立即返回由 `runtime_inbox_test` 的 `inbox.concurrent_*` 覆盖。
- mock 服务：Bun `Bun.serve` 或 Python `http.server` 提供 mock console/models/usage/Anthropic SSE/OpenAI SSE（参考已移植 opencode 测试的 handler 写法）。
- fixture 会话：`tests/fixtures/sessions/`（当前日志格式小会话、带 compaction/context_edit、带 waiting task/uncertain effect）。
- 存储优化回归：`tests/kernel_storage_optimization_test.cpp`（大值 blob 去重/解析/GC、日志 doc_patch 编码与文档定义声明、entries/tasks/docs/journals 物理拆分、entries.log 不重写与快照 entriesHash 校验、task-scoped effect 退休、checkpoint 后旧日志回收、缓存命中重开）；`runtime_granted_test` 覆盖 Host 级 granted.read 缓存（size+mtime 校验/写入失效/外部变化刷新）。

## 4. 各阶段验收清单

### S1（Durable Log & Fold）
- [x] `log_write_test`：commit 行 crc/seq 校验；group commit 并发安全；段滚动（>64MiB 可配小值测试）。
- [x] `log_torn_test`：末尾截断/坏 crc/空行/中间损坏（只读停/可写 fail 或截断）行为符合 `log.md` §2。
- [x] `fold_test`：逐 op 折叠、CAS 校验、未知 op/版本 fail-closed。
- [x] `snapshot_test`：快照写/校验/选择最新有效/stateHash 不符回退全量；只读不清理旧快照。
- [x] `readonly_test`（I6）。
- 退出：`ctest` 含以上全绿；`thinking_kernel` 无 QuickJS/libuv 依赖（link 检查）。

### S2（Task · Signal · Effect · Recipe · View）
- [x] `task_machine_test`：状态迁移 CAS 表全覆盖（`log.md` §3.3）；phase 机；yield/wait/sleep/done/fail/completing；假 StepExecutor。
- [x] `scheduler_test`：确定性排序/并发上限/locks/wake 扫描；`wakeState` 真值表（含 completing/在飞 effect）。
- [x] `ownership_test`：子任务 abort 后序；completing 等所有物；子会话 session 等待（mock 回调）。
- [x] `effect_test`（I3 内核部分）：intent/result/uncertain/onUncertain 三分支/重复 result。
- [x] `signal_test`：latest-wins；waiting 满足即 requeue；先写 signal 后等待立即满足。
- [x] `recipe_test`：recipe 校验、contextHead/compaction/context_edit 投影（输入校验；渲染在 S4 测 I4）。
- [x] `view_test`：窗口 50/100 规则；loadEarlier/fillGap/resume；view.commit 增量（新增/滑出/文档/task）。
- [x] 混沌：`chaos_commit_test` 在假 Executor 上每个 outcome 边界 kill 重开（I2）。
- 退出：以上全绿；内核 API 冻结。

### S3（Runtime · View · CLI · TUI 最小）
- [x] `js_pool_test`：step 隔离（I5）、class id 每 runtime、泄漏断言、内存/超时中断。
- [x] `js_determinism_test`：虚拟时钟/sleep/random 种子/重放；两进程同日志同 registry 同 step 调用序列。
- [x] `effect_providers_test`：fs（textfile 迁移接线）/process（超时杀进程组、取消）/net（mock，重定向/超时/取消）/crypto/granted（SQLite credential 表读写与 RMW、未授予 fail-closed）/llm-stream 基础（mock SSE）。
- [x] `fence_test`：sandbox 写越界 `fence_denied` 不落盘；full 无围栏。
- [x] `chaos_step_test`：随机 kill（step 前后/effect intent 后/result 前/commit 前后）→ 重开正确（I2/I3）。
- [x] `c_api_test`：`thinking_host_new/submit/poll` JSON 形状；timeout=0 非阻塞；shutdown 后安全释放；多线程调用串行。
- [x] `cli_test`：new/prompt/show/fold/export/host/view 基本路径。
- [x] TUI 最小可运行（人工）：会话列表、打开、发消息、流式 Markdown（基础问题/代码块）、玩具工具卡、审批卡、退出；TUI 纯逻辑单测。
- 退出：以上全绿，sanitizer 绿，TUI 手测通过。

### S4（Extensions & Agent as Tasks）
- [x] `registry_test`：manifest 加载/hash/缺扩展 missing/热更新版本闸门（旧任务 fail `definition_version_mismatch` 或 upgrade）。
- [x] `generation_test`（mock SSE）：流式文本/thinking/tool_use 落库；工具批串行/结果顺序；steer/follow_up 队列边界；retry 分类与退避；streamedOutput 不重试；overflow 压缩重试；runFailure 枚举。
- [x] `coding_test`：Read/Write/Edit（hashline `textfile` 文档重建/seen 守卫/stale recovery，C++ hashline 单测已在 `tests/hashline_test.cpp`；Read 透传 offset/limit 到 `fs.read` 并只 journal 分片+全文 tag）/Ls/Grep/Glob/Bash 超时截断/read-image；`--THINKING-TODO--` 走普通路径；`todo_read`/`todo_write` 编号行、授权登记、合并/完成记录/单 in_progress/非法拒绝/旧形状 coerce。
- [x] `approvals_test`：ask 模式 gate wait→signal→允许/拒绝；重启重入同 key；auto 自动放行；approval_resolved。
- [x] `compaction_test`：阈值公式/输出预留/microcompact 规则（保 5 组/护 error 与媒体/256 门槛）/双熔断/摘要落 entry/重注入 project_instructions。
- [x] `reminders_test`：预算 50/25/10、用户输入 re-anchor、compaction re-arm、每 turn≤3、同字节去重、doom 单签名 3 批每情节一次、maxTurns 0。
- [x] `prompt_test`：九段装配确定性（同输入同字节、空段省略、tools 摘要 override/首句、environment 行省略、AGENTS 32KiB 截断/排序、addendum）；`prompt` 文档与 recipe sections hash 一致。
- [x] `subagent_test`：fresh/history_seeded/background；等待 session 终态；只读视图；abort 级联。
- [x] `codemode_test`：嵌套调用 journal 重放、abort 取消、10min 缺省超时、diverged 报错、输出 spill。
- [x] `spill_test`、`todo`（含在 `coding_test` 的 todo_read/todo_write 用例）、`mcp_test`（stdio mock server 基本 tools/list+call）、`opencode_integration_test`（命令 login/login_select/login_api_key/login_cancel、401 强刷重试不降级、目录缓存、用量事件、opencode-go 路由两轮工具后继续 prepare/request 不误报 `no_model`；mock console）。
- [x] `recipe_bytes_test`（I4 全场景回归）。
- [x] 端到端：mock SSE 多轮工具循环 + 审批 + compaction + resume/fork + 重启混沌（`tests/e2e/{mock_wire.ts,e2e_agent_test.cpp,chaos_restart_test.cpp}`；fork 本体在 T5.2 补）。
- [x] `tui_host_test`：真实 Host/视图协议接线（OS 单实例锁/PID、slash `/rename /effort /access /approval /fork /new /sessions /inspect /model /export`、`loadEarlier` 窗口回补、真实条目渲染、模型目录/setModel 落盘、API Key 登录、登录 `code` 即时事件/success 不翻回/取消慢流程 shutdown 不阻塞、builtins + mock SSE 流式纯文本→工具审批 gate→允许→tool_result→最终答复、多会话 `--new`/`--session`/最近活跃恢复/`/new` 继承模型）；`tui_prototype` 保留 `--demo` UI 键鼠/弹层回归。
- 退出：以上全绿；TUI 完整功能手测（登录卡、子代理页签、检查面板、/命令）。

### S5（导出 · 收尾 · 发布 v0.1）
- [x] `runtime_export_test`：Markdown/JSONL 导出确定性、只读、不写会话目录（I6）。
- [x] `runtime_fork_test` / `runtime_view_properties_test`：父链前缀继承、父删除报错、view 跨 fork 窗口与分页/窗口/并发写性质。
- [x] 多会话索引/listSessions/rename/归档语义。
- [x] 三端构建（macOS/Linux/Windows CI 配置）；sanitizer 全绿（本机 macOS Debug+ASan 全量验证，Linux/macOS 6 条 sanitizer leg 由 CI 运行；Windows 构建腿 THINKING_BUILD_TESTS=OFF）。
- [x] 文档完成：architecture/spec/extension-guide/consumption（`find_package(thinking CONFIG)`、FetchContent、C ABI 动态库加载、options）。
- [x] `v0.1.0` tag；LICENSE（MITNC-1.0）与 NOTICE/致意检查。

## 5. 测试目录约定

```
tests/
  kernel_*_test.cpp            # C++ 单测（ctest，命名 <area>_<what>_test）
  runtime_*_test.cpp / .py     # 运行时/CLI/混沌（Python 驱动可，用 tests/_bin.py 定位 CLI）
  fixtures/{sessions,mock}/
  support/engine/*.ts          # Bun 垫片（已存在）
  opencode/*.test.ts           # Bun 单测（已存在）
  tui_prototype_test.cpp       # TUI --demo UI（RTXUI TimelineScreen 键盘/鼠标/流式/审批/弹层）
  tui_host_test.cpp            # TUI 真实 Host（锁/PID、slash/视图文档、条目渲染、登录即时事件/取消、builtins+mock SSE 流式/审批）
src/demo/…                     # C++23 + RTXUI TUI 源码
extensions/…                   # 扩展 TS 源码 + dist/
```

- 新增测试必须命名并在 `CMakeLists.txt`（C++/Python）或 `bun test` glob 下自动纳入；`ctest -N` 能看到。
- 所有测试 headless、不弹窗、零真实网络（mock HTTP/SSE；凭据用临时目录/环境变量）。
