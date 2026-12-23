// Compaction 阈值/预算纯函数（常量冻结见 extensions.md §2.6）。
export const AUTOCOMPACT_BUFFER_TOKENS = 13000;
export const DEFAULT_OUTPUT_RESERVE_TOKENS = 32000;
export const MIN_OUTPUT_RESERVE_TOKENS = 21000;
export const OUTPUT_RESERVE_WINDOW_RATIO = 0.08;
export const MICROCOMPACT_KEEP_RECENT_GROUPS = 5;
export const MICROCOMPACT_THRESHOLD_RATIO = 0.9;
export const MICROCOMPACT_THRESHOLD_BUFFER_TOKENS = 2000;
export const MICROCOMPACT_MIN_TOKEN_SAVINGS = 256;
export const MAX_COMPACTION_CONSECUTIVE_FAILURES = 3;
export const RAPID_REFILL_TOOL_TURN_THRESHOLD = 3;
export const MAX_CONSECUTIVE_RAPID_REFILLS = 3;

export interface ContextUsageLike {
  input?: unknown;
  cacheRead?: unknown;
}

export function isUsableContextUsage(usage: unknown): boolean {
  if (!usage || typeof usage !== "object") return false;
  const record = usage as ContextUsageLike;
  const input = record.input;
  const cacheRead = record.cacheRead;
  if (typeof input !== "number" || !Number.isFinite(input)) return false;
  if (typeof cacheRead !== "number" || !Number.isFinite(cacheRead)) return false;
  return input + cacheRead > 0;
}

export function outputReserveTokens(window: number, maxOutputTokens?: number): number {
  const safeWindow = Number.isFinite(window) && window > 0 ? window : 0;
  const cap = typeof maxOutputTokens === "number" && Number.isFinite(maxOutputTokens) && maxOutputTokens > 0
    ? Math.floor(maxOutputTokens)
    : DEFAULT_OUTPUT_RESERVE_TOKENS;
  const proportional = Math.max(MIN_OUTPUT_RESERVE_TOKENS, Math.floor(safeWindow * OUTPUT_RESERVE_WINDOW_RATIO));
  return Math.min(cap, proportional);
}

export interface CompactionBudgetConfig {
  reserveTokens?: number;
  maxOutputTokens?: number;
}

export function autoCompactThreshold(window: number, cfg: CompactionBudgetConfig = {}): number {
  const safeWindow = Number.isFinite(window) && window > 0 ? window : 0;
  const configured = typeof cfg.reserveTokens === "number" && Number.isFinite(cfg.reserveTokens) && cfg.reserveTokens > 0
    ? Math.floor(cfg.reserveTokens)
    : 0;
  const reserve = Math.max(configured, outputReserveTokens(safeWindow, cfg.maxOutputTokens));
  return Math.max(0, Math.floor(safeWindow) - reserve - AUTOCOMPACT_BUFFER_TOKENS);
}

export function microcompactThreshold(autoThreshold: number): number {
  if (!Number.isFinite(autoThreshold) || autoThreshold <= 0) return 0;
  const threshold = Math.floor(autoThreshold);
  return Math.max(
    0,
    Math.min(Math.floor(threshold * MICROCOMPACT_THRESHOLD_RATIO), threshold - MICROCOMPACT_THRESHOLD_BUFFER_TOKENS),
  );
}

export function estimateTokens(text: string): number {
  return text.length === 0 ? 0 : Math.ceil(text.length / 4);
}
