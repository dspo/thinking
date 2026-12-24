# 架构决策记录索引（v0.1.0）

`docs/plan.md` §9 的顶层决策 D1–D14 已随 S1–S5 落地；实现期在规格缺口/权衡处新增 ADR 0001–0025（均为“接受”）；ADR 0024 记录 2026-12-24 用户裁决将 TUI 从 Bun+Ink 切换为 C++23 + RTXUI（原型先行，同日批准后完成真实 Host/视图协议接线）；ADR 0025 记录制品拆分为 `thinking-kernel` / `thinking-runtime` / `thinking-extensions` 与宿主提供 QuickJS-ng 契约。

## 计划决策（D1–D14）

- D1 内核 C++23、零 QuickJS/libuv 依赖；JS 可弃；CMake+Ninja+vcpkg。
- D2 日志为唯一在线存储（JSON 行+crc+fsync；确定性 ID；可校验快照/迁移）。
- D3 等待即已提交 phase；`wakeState` 内核派生；abort 自底向上。
- D4 效应三类 + `effect_uncertain` 一等结果（atMostOnce 不自动重试）。
- D5 扩展 `name@version`；会话只存名字；registry 快照进 recipe。
- D6 fork = 新日志 + 父指针 + 只读共享前缀。
- D7 不做外部 agent 会话格式适配器；只提供自有 Markdown/JSONL 导出。
- D8 独立仓、main 直推；TUI 为 C++23 + RTXUI 单进程（ADR 0024；旧 Bun+Ink 已删除）。
- D9 `effect_uncertain` 默认 `ask`；`retry` 须声明幂等安全；内核绝不隐式重试 atMostOnce。
- D10 `live` 补丁形状与 ≤20Hz 节流、提交前 flush、不落日志。
- D11 许可证 MITNC-1.0（见 `LICENSE`/`NOTICE`）。
- D12 快照频率/截断策略由实现定并记 ADR（保守：只增不截、快照仅加速）。
- D13 内建扩展全带（`todo`/`warming` 等）。
- D14 测试/文档/发布纪律（阶段验收门、fixture/混沌、v0.1.0 tag）。

## 实现期 ADR

| ADR | 主题 |
|---|---|
| [0001](0001-log-snapshot-policy-and-migration.md) | 分层日志、Checkpoint/blob 策略与未发布单格式 |
| [0002](0002-requeue-wakeup-states.md) | 等待满足的 requeue 与 wakeState 状态 |
| [0003](0003-extension-ctx-state-and-draft-ops.md) | 扩展 ctx 快照/增量与 draftOps |
| [0004](0004-generation-turn-effect-base-and-tool-bridge.md) | generation 回合 effectBase 与 tool 桥 |
| [0005](0005-coding-tools-textfile-sync.md) | coding 工具与 textfile/snapshot 同步 |
| [0006](0006-compaction-policy-and-fuse-state.md) | 压缩策略/微压缩/熔断状态 |
| [0007](0007-prompt-assembly-state-and-sync-discovery.md) | 九段提示装配与同步目录发现 |
| [0008](0008-reminders-state-and-turn-limit.md) | 提醒预算/doom 状态与 maxTurns |
| [0009](0009-resilience-retry-streamed-401.md) | 重试分类/streamed 守护/401 刷新 |
| [0010](0010-recipe-render-wires.md) | recipe 渲染三 wire 与 I4 |
| [0011](0011-subagent-task-and-cascade.md) | subagent 任务、子会话与 abort 级联 |
| [0012](0012-codemode-sandbox-journal-and-spill.md) | codemode 沙箱/子 journal/spill |
| [0013](0013-mcp-dynamic-tools-and-misc-structured.md) | MCP 动态工具与 misc（title/usage/structured） |
| [0014](0014-opencode-wiring-invoke-route-auth.md) | providers-opencode 接线/invoke/路由鉴权 |
| [0015](0015-tui-complete-markdown-login-inspect-subagent.md) | 完整 TUI（Markdown/登录/检查/子代理/命令） |
| [0016](0016-e2e-mock-wire-chaos-restart-fixtures.md) | e2e mock wire、真实 kill 重启与 fixture |
| [0017](0017-runtime-thread-stack-and-sanitizer-budgets.md) | Host 线程栈与 sanitizer JS 栈/等待预算 |
| [0018](0018-export-markdown-jsonl.md) | 导出 Markdown/JSONL 格式与 host/CLI/TUI |
| [0019](0019-fork-parent-chain-archive-view-properties.md) | fork 父链视图/ID 冲突/归档与视图性质 |
| [0020](0020-install-export-consumption.md) | 安装/CMake 包导出与消费冒烟 |
| [0021](0021-cross-platform-windows-branches-and-ci.md) | 跨端 Windows 分支、vcpkg 完整依赖与 CI |
| [0022](0022-host-concurrency-serial-v1-and-timers.md) | Host 提交并发/长活 step 出锁、v1 串行调度与真实定时器 |
| [0023](0023-review-followups-deferred-ordinal-todo-title.md) | 延迟命令 deferred 回执/错误事件、精确 effect ordinal 与 todo 已知条目标题保留 |
| [0024](0024-tui-rtxui-replacement-prototype.md) | TUI 切换为 C++23 + RTXUI（删除 Bun+Ink；原型获批并完成真实 Host 接线） |
| [0025](0025-artifact-split-host-quickjs.md) | 三块制品拆分（kernel/runtime/extensions）与宿主提供 QuickJS-ng、prelude 嵌入 |
