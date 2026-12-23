# ADR 0003：扩展 StepCtx 的状态快照与任意 draftOp 入口

- 状态：接受（T4.1）
- 背景：`docs/spec/runtime.md` §5 的 StepCtx 列出了 entry/doc/signal 写入与 effect/journal，但 `generation` 等扩展 phase 需要读取会话文档/条目/任务/recipe 快照，并写 `recipe`、子 `task` 等 op；规格未显式给出读取面与 recipe/task 写入方法。
- 决策（最小增量，不改既有字段/语义）：
  1. `StepCtx.session` 为只读 JSON 快照：`{sessionId, seq, entries, entryOrder, head, docs, tasks, effects, signals, recipes, registry}`（内核 `stateToJson` + registry snapshot）。
  2. `StepCtx.draftOp(op)` 将任意合法 op（经 kernel `parseOp` 校验）按序推入本次 step 的 draftOps，与 `appendEntry/setDoc/emitSignal/emit` 同提交。
  3. `StepCtx.hash64(text)`（xxh3_64 16hex）与 `StepCtx.sha256(text)`（64hex）为纯确定性工具；用于扩展计算 section/tool hash、bodyHash 与 runId，不改变 effect/journal 语义。
  4. T4.1 测试用私有文档 `x.generation.llm`（`{url, wire?, headers?, model?, provider?}`）注入 mock SSE endpoint；后续 T4.9/T4.13 由真实 provider 路由取代，不写入冻结核心 doc 形状。
- 影响：仅扩展 API 增量；kernel/runtime/spec 现有形状与不变量不变。
