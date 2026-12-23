# ADR 0006：compaction 预算阈值、熔断状态与 generation 集成

- 状态：接受（T4.5）
- 背景：extensions.md §2.6 给出阈值公式与熔断规则，但未规定 generation prepare 如何在多轮间持久化熔断状态、compact 子任务失败如何重试/熔断，以及 rapid-refill 计数时点。
- 决策：
  1. `extensions/compaction/src/policy.ts` 冻结并导出全部常量与纯函数（`isUsableContextUsage`、`outputReserveTokens`、`autoCompactThreshold`、`microcompactThreshold`、`estimateTokens`）供 generation 与测试共用；`tests/compaction/policy.test.ts` 验证公式边界。
  2. generation 在 `live.compaction` 持久化 `{consecutiveFailures, consecutiveRapidRefills, disabledByFailures, pendingTaskId, lastSuccessSeq}`；新 run 启动重置。prepare 在有长上下文时：先处理 pending compact 子任务终态（done 清失败并记 lastSuccessSeq；failed 累计失败，≥3 设 disabledByFailures 并 `ctx.emit("compaction_disabled",...)`）；随后按阈值触发 microcompact（追加 `context_edit`）与 auto compaction（创建 owner=generation 的 `compact@1.0.0` 子任务并 Waiting task:<id>，完成后重入 prepare）。
  3. rapid-refill：成功压缩后若在 <3 个工具轮再次触发自动压缩，累计 `consecutiveRapidRefills`，≥3 熔断写 `compaction_disabled`；≥3 工具轮则清零。
  4. `compact@1.0.0` 单 phase `run`：以固定 `SUMMARIZATION_SYSTEM_PROMPT`/`SUMMARIZATION_PROMPT` + 上一摘要 + 活动转录构造请求（同 x.generation.llm endpoint，effect args 带 `cacheRetention:"none"`，class idempotent）；成功 append `compaction {summary, head:last non-meta entry id, tokensBefore, tokensAfter}`；失败 Failed 由 generation 熔断计数。
  5. 测试可在私有文档 `x.compaction {autoCompactThreshold?, microcompactThreshold?, window?, reserveTokens?, maxOutputTokens?}` 覆盖默认阈值以稳定驱动集成测试；默认仍按公式取 agent/window。microcompact 保持最近 5 组、保护 isError 与 image 块、总节省 <256 tokens 全有全无。
- 影响：仅扩展运行时状态与私有配置 doc；核心 doc/entry schema 不变。
