# ADR 0008：reminders 状态持久化、预算线整数标记与 maxTurns

- 状态：接受（T4.7）
- 背景：extensions.md §2.8 定义预算/doom 规则与 `live.reminders` 状态，但未给出与冻结整数 JSON（无浮点）的兼容编码及 maxTurns 计数基准。
- 决策：
  1. `extensions/reminders/src/logic.ts` 纯状态机：输入 entries 快照 + `{window, estimateTokens}`；输出新状态/待落盘 reminder 文本/事件。`live.reminders` 持久化 `budgetTriggered`（整数百分线标记 50/25/10，对应 0.5/0.25/0.1）、`doomStreaks/doomWarned/lastBatchSignatures/lastRealUserId/lastCompactionId/processedAssistants/warningsThisTurn/turnKey`；不使用 JS 隐藏状态，重放同 entries/state 不重复注入。
  2. 预算线：remaining=window-estimate，fraction=remaining/window；一次观测最多一条，选择“已跌破且未触发”的最深线（最小阈值），写入整数标记；文本用整数近似 tokens/百分比；同字节已在活序列则跳过。
  3. doom：每 assistant 批提取去重 tool_use 签名 `name:stableJson(args)` 连续批计数；空批/断档签名清零对应 streak/warned；streak>=3 且本 episode 未 warned → emit `doom_loop{signature,streak,tool}` + 入队 reminder；每 turn 总提醒 ≤3；真实用户输入（忽略 `<todo-list>`/`<runtime-context>`/`<harness type=`）变化 re-anchor 清 budget/streak/warned；新 compaction entry 清 budgetTriggered 实现 re-arm。
  4. reminder 落盘为 `custom {customType:"thinking.reminder", data:{kind,text}}`；generation requestMessages 把这类 custom entry 作为尾部 user 消息渲染，prepare 本地 entries 同步追加 pending reminder 以保证 recipe bodyHash 与 request body 一致。
  5. `agent.maxTurns > 0` 时按本次 run（seq > runStartSeq）的 assistant 回合数计数，达到上限写 `live {status:"idle",runId:null,runFailure:"turn_limit"}` 并 Failed `turn_limit`；缺省 0 表示无硬顶。
- 影响：仅 reminders 逻辑、live 私有状态与 request 渲染；核心 schema 不变。
