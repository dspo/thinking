// 模型输出 token 预算：参考 pi-durable 的 clampMaxTokensToContext 口径。
// 模型目录给出单次输出上限 maxTokens（limit.output），请求时可被更窄的配置覆盖；
// 真正下发前再按模型上下文窗口与输入估算收敛，避免 input + max_tokens 越过窗口。
export const DEFAULT_MAX_TOKENS = 16384;
export const CONTEXT_SAFETY_TOKENS = 4096;
export const CONTEXT_SAFETY_RATIO = 0.15;
export const MIN_OUTPUT_WITH_RATIO_MARGIN = 32768;
export const MIN_MAX_TOKENS = 1;

// 与 pi-durable packages/ai/src/api/simple-options.ts 同语义：
//   margin = max(4096, ceil(input * 0.15))
//   room = contextWindow - input - margin
//   若 room < 32768，则 room = min(32768, contextWindow - input - 4096)（小窗口只留固定安全余量）
//   return min(maxTokens, max(1, room))
export function clampMaxTokensToContext(
  contextWindow: number | undefined,
  inputTokens: number,
  maxTokens: number,
): number {
  const safeMax = Number.isFinite(maxTokens) && maxTokens > 0 ? Math.floor(maxTokens) : DEFAULT_MAX_TOKENS;
  if (typeof contextWindow !== "number" || !Number.isFinite(contextWindow) || contextWindow <= 0) {
    return Math.max(MIN_MAX_TOKENS, safeMax);
  }
  const input = Number.isFinite(inputTokens) && inputTokens > 0 ? Math.ceil(inputTokens) : 0;
  const margin = Math.max(CONTEXT_SAFETY_TOKENS, Math.ceil(input * CONTEXT_SAFETY_RATIO));
  let room = contextWindow - input - margin;
  if (room < MIN_OUTPUT_WITH_RATIO_MARGIN) {
    room = Math.min(MIN_OUTPUT_WITH_RATIO_MARGIN, contextWindow - input - CONTEXT_SAFETY_TOKENS);
  }
  return Math.min(safeMax, Math.max(MIN_MAX_TOKENS, Math.floor(room)));
}
