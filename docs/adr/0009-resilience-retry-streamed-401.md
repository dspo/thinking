# ADR 0009：重试/流式抑制/401 策略与 generation 集成

- 状态：接受（T4.8）
- 背景：extensions.md §4 定义了错误分类表/正则、退避策略、streamedOutput 抑制与 opencode 401 不降级；需要明确在 generation request phase 的持久化与 effect key 处理。
- 决策：
  1. `extensions/generation/src/resilience.ts` 导出 `DEFAULT_RETRY_POLICY`、`classifyError(message,status?,errorType?,errorBody?)`、`retryDelayMs(attempt,policy,random)`、`STREAMED_OUTPUT_NOT_RETRIED`。分类顺序：errorBody 提取 code/type（error.code/error.type、type、code，含数字）及 errorType 查 `PROVIDER_CODE_CLASS` → overflow 文案正则 → HTTP 状态表 → 网络/传输错误 → fatal。退避 `min(maxDelay, base*2^attempt)`，jitter 时系数 [0.75,1.25]。
  2. `LlmStreamProvider::perform` 结果（成功/失败）附加 `streamedOutput` 字段；失败响应保留 errorClass/status/errorBody。
  3. generation request failure：
     - 401 + provider=opencode：首次标记 `live.resilience.authRetried` 并同 body 重试一次（新 effectBase）；仍 401 发 `ctx.emit("login",{state:"expired",provider})` 并终止 run（model_error），不切 fallback。
     - overflow：置 `live.resilience.forceCompact` 并 Yield prepare；prepare 无视 auto 阈值强制创建 compact 子任务完成后再请求；连续失败熔断则 run 以 `overflow_compaction_failed` 失败。
     - retryable 且未流式输出：`live.resilience.attempts < 5` 时 `ctx.sleep(delay)` 后退避重试（Yield request + checkpoint.effectBase+1，同一 body 字节）；达上限 model_error。
     - retryable 且已流式输出：不重试，`ctx.emit("retry_suppressed",...)`，错误前缀 `STREAMED_OUTPUT_NOT_RETRIED:`，半截输出不落 assistant entry。
     - fatal：直接 model_error；404/no_model 映射 no_model。
     - 成功响应重置 live.resilience 计数/401 标记。
- 影响：仅 generation 私有 live.resilience 状态与 LLM provider 结果附加字段；核心 op/log schema 不变。
