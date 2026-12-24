# ADR 0023：第二轮评审修复（延迟命令回执、精确 effect ordinal、todo 已知条目标题）

- 状态：接受（评审反馈处理，2026-12-24）
- 背景：v0.1.0 二轮评审提出 4 项非阻塞意见：活动会话延迟命令返回伪造 `pending-*` ID 且文档未记录；`drainPending` 丢弃延迟命令 dispatch 错误；generation 请求步固定 `effectBase +32` 依赖未验证上限；`todo_write` 已知条目覆盖标题与 pi-harness `writeGroups` 不一致。
- 决策：
  1. 延迟命令回执统一带 `"deferred":true`，**不返回伪造的 `inboxId`/`taskId`**；真实 ID/状态经 `view.commit`/`task.changed` 可见。`drainPending` dispatch 失败推送 `{type:"error", session?, code, message, command, commandId}` 事件，`commandId` 对应 submit 信封 `id`；成功延迟命令由提交态/事件反映，不补回执。`docs/spec/runtime.md` §4.1/4.2 同步。
  2. `StepCtx.nextEffectOrdinal(phase?)`：当前 phase（或省略）返回 Host 本 step 已消耗后的精确下一 ordinal；其它 phase 从 step 起始的已提交会话快照 `effects` 中按 `<taskId>:<phase>:` 前缀求最大 ordinal +1。generation 在所有跨 phase yield 的 checkpoint（`prepare→request`、`request→tools`、`request→prepare`（重试/overflow/follow_up）、`tools→prepare`）用 `ctx.nextEffectOrdinal(targetPhase)` 精确写入 `effectBase`，移除 `+32` 启发式；同轮崩溃重入仍使用同一 checkpoint 基址命中 journal（I3 不变量不变）。
  3. `todo_write` 已知条目 id 保留原 title（入参 title 仍须非空但不覆盖）；其余显式字段更新语义与单 `in_progress` 不变。`extensions/coding` 描述、`docs/spec/extensions.md` §2.13 与 `tests/runtime_coding_test.cpp` 同步。
- 影响：不影响日志/状态 schema；runtime JSON 协议仅增量 `deferred` 字段与错误事件字段；StepCtx 增加确定性只读方法（无隐藏状态）。
