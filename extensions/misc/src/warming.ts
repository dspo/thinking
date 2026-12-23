// warming（默认关）：TTL 90% 时判断是否值得以 maxTokens=1 预热；预算/未知策略不重放。

export interface WarmingOptions {
  enabled?: boolean;
  ttlMs?: number;
  elapsedMs?: number;
  continuationProbability?: number;
  missCost?: number;
  warmCost?: number;
  threshold?: number;
  budgetThinking?: boolean;
}

export function shouldWarm(options: WarmingOptions): boolean {
  if (options.enabled !== true) return false;
  if (options.budgetThinking === true) return false;
  const ttl = typeof options.ttlMs === "number" && Number.isFinite(options.ttlMs)
    ? Math.max(0, options.ttlMs)
    : 0;
  if (ttl <= 0) return false;
  const elapsed = typeof options.elapsedMs === "number" && Number.isFinite(options.elapsedMs)
    ? options.elapsedMs
    : 0;
  if (elapsed < ttl * 0.9) return false;
  const probability = typeof options.continuationProbability === "number" &&
      Number.isFinite(options.continuationProbability)
    ? options.continuationProbability
    : 0;
  const missCost = typeof options.missCost === "number" && Number.isFinite(options.missCost)
    ? options.missCost
    : 0;
  const warmCost = typeof options.warmCost === "number" && Number.isFinite(options.warmCost)
    ? options.warmCost
    : 0;
  const threshold = typeof options.threshold === "number" && Number.isFinite(options.threshold)
    ? options.threshold
    : 0;
  return probability * missCost - warmCost >= threshold;
}

export const WARMING_TTL_RATIO = 0.9;
export const WARMING_MAX_TOKENS = 1;
