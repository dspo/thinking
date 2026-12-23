# ADR 0011：`subagent` 任务、子会话与 abort 级联

- 状态：接受（T4.10）
- 背景：`extensions.md` §2.5 要求 `dispatch` 工具与 `subagent@1.0.0` 任务：fresh/history_seeded/background 子会话、父会话 `live.tools` 关联 childSession、`Waiting{waitingOn:["session:<child>"]}`、背景结果 signal、abort 级联与只读视图。

- 决策：
  1. `dispatch` 工具在父会话通过 `ctx.draftOp` 创建确定性任务 id 的 `subagent@1.0.0` 任务（`phase:"run"`，checkpoint `{task,mode,name,callId}`）；非 background 时 owner 为当前 `tool` 任务，工具返回内部 `defer {waitingOn:["task:<subagentTaskId>"]}` 并合并 checkpoint；wake 后直接读取该任务 `result` 作为工具结果（不重复 spawn）。`extensions/thinking.d.ts` 的 `ToolResult` 增加索引签名以承载该内部标记，模型可见输出仍只有 `output/isError/details`。
  2. background 模式：子任务 owner 置 null（会话内独立根任务），`tool` 立即返回 `{background:true,sessionId,taskId}` 并结束，因此父 generation/tool 不因等待子会话而阻塞；`sessionId` 由 `sha256(parentSessionId:subagentTaskId:task)` 前 32 位 UUID 变体预测，与 Host 实际创建一致。父会话 abort 仍会遍历全部根任务级联中止该后台子任务。
  3. `subagent@1.0.0` run phase：`ctx.effect("subagent.spawn",{task,mode,name},{class:"idempotent"})` 在子会话创建 `header.json`+meta doc（`parent`、`ownerTaskId=<subagentTaskId>`、fresh `forkedFrom:null` / history_seeded `forkedFrom=parent.head`；复制 agent 与 `x.generation.llm`/`x.compaction` 私有配置）；写子会话初始 `inbox` prompt 与根 `generation@1.0.0` 任务；更新父 `live.tools[callId].childSession`；返回 `Waiting{waitingOn:["session:<childId>"],checkpoint:{...,childSessionId,dispatched:true}}`。wake 后 `ctx.effect("subagent.read",...)` 取子会话最后 assistant 文本，结束为 `{sessionId,taskId,ok,text}`。
  4. Host `isSessionTerminal` 判定子会话：所有任务终态且存在非 owner 的根 `generation@1.0.0` 任务；`notifySubagentParents` 仅对 `mode=background` 的 owner 任务对应子会话写父会话 signal `subagent:<childId>`（name `subagent`, version 1, value `{ok,text}`）并发 `event` `subagent_finished`；父会话已 abort 时不写完成 signal。
  5. abort 级联改为深度优先先中止所有 `meta.parent` 子会话，再中止父会话根任务树；`AbortCoordinator` 传入 Host `isSessionTerminal` 回调，使等待 `session:<child>` 的 `subagent` 任务在子会话终态后落 `failed{errorKind:"aborted"}`。中止后父/子 live 均写 `status:"idle"`、`runId:null`、`runFailure:"aborted"`，清 `pendingGate`，未完成 `live.tools` 标 `error`。

- 影响：新增 `extensions/subagent` 扩展与 `runtime_subagent` 测试；Host 命令/执行引擎新增 subagent 效应与子会话通知；既有任务/日志 op schema 不变；只读视图 `openView {readOnly:true}` 可查看子会话且拒绝写命令。
