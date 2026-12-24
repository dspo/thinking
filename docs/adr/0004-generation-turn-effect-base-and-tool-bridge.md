# ADR 0004：generation 多轮 effect ordinal 基址与工具/审批桥

- 状态：接受（T4.2）
- 背景：
  1. `kernel.md` §5 将 effect key 固定为 `<taskId>:<phase>:<ordinal>`，且重入同 phase 从 0 重放以命中缓存。但 `generation` 任务会循环 `prepare→request→tools→prepare→request…`；同一 `request` phase 的后续 turn 若仍从 ordinal 0 开始会命中上一轮 `llm.stream` 结果，无法发起第二次模型请求。
  2. `tool@1.0.0` / `approvals` 需要在 QuickJS step 内调用其他扩展注册的 `ToolDef.execute`、工具元数据/路径摘要与 `beforeTool/afterTool` wrap 链；冻结 StepCtx 未列出这些跨扩展调用入口。
- 决策：
  1. `generation` 在 `Yield{nextPhase:"request"}` 的 checkpoint 写入 `effectBase`（该 task 的 `request` phase 已有最大 ordinal + 1；确定性地从 `ctx.session.effects` 计算）。Host 执行 phase 时把 checkpoint 中 `effectBase`（非负整数）作为该次 step 的 ctx.effect ordinal 起点。因此：同一轮崩溃重入使用同一 checkpoint/base，命中已有 `llm.stream` 结果；跨 turn 进入新 request 使用新 ordinal，不误命中旧结果。key 语法仍保持 `<taskId>:<phase>:<ordinal>`。
  2. Host step 脚本加载注册表全部扩展 bundle 到 fresh QuickJS 上下文（定义数组），并在 `ctx` 上注入只读/调用类辅助：`ctx.callTool(name,args)`（异常转 `{output,isError:true}`）、`ctx.toolInfo(name)`、`ctx.toolPaths(name,args)`、`ctx.runWraps(target,hook,payload,finalFn)`（按注册表顺序包裹）。不引入跨 step JS 状态。
  3. `approvals` 通过 `tool@1.0.0` 的 `beforeTool` wrap 实现：ask 模式 + 非只读/requiresApproval 工具计算 `approval:<sha256(canonical({tool,args,paths})).slice(32)>`；已有 approvals doc allow→next，deny→`{block:"user denied"}`，否则 `{sleep:{signalKey:key}}`。tool 任务将 sleep 落 `live.pendingGate`/`live.tools waiting` 并 `Waiting(signal:<key>)`；唤醒从头重跑 wrap，读 approvals doc 完成 allow/deny。
  4. `tool_result` entry 由 `tool` 任务写 `{toolUseId,name,content,isError}`；deny/工具异常写 `isError:true`。
- 影响：仅扩展侧 checkpoint 私有字段与 Host step 上下文辅助增量；kernel 日志 schema 与 effect key 语法不变。
- 补充（ADR 0023）：`StepCtx.nextEffectOrdinal(phase?)` 提供精确的下一 ordinal（当前 phase 为 Host 实时计数，跨 phase 从已提交会话快照计算），generation 的 yield 不再使用固定步长 `+32`。
