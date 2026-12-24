// 输出 token 预算（对齐 pi-durable clampMaxTokensToContext 口径）。
import { expect, test } from "bun:test";
import { clampMaxTokensToContext, DEFAULT_MAX_TOKENS } from "../extensions/max_tokens.ts";

test("max_tokens: clamp to context window with pi-durable safety margins", () => {
  expect(DEFAULT_MAX_TOKENS).toBe(16384);
  // 无窗口：直接使用模型/配置上限（至少 1）。
  expect(clampMaxTokensToContext(0, 1000, 8192)).toBe(8192);
  expect(clampMaxTokensToContext(undefined, 1000, 8192)).toBe(8192);
  expect(clampMaxTokensToContext(0, 0, 0)).toBe(DEFAULT_MAX_TOKENS);
  // 大窗口：maxTokens 本身更小，保持不变。
  expect(clampMaxTokensToContext(1_000_000, 50_000, 384_000)).toBe(384_000);
  // 15% 输入余量生效（room >= 32768 分支）。
  expect(clampMaxTokensToContext(200_000, 100_000, 384_000)).toBe(85_000);
  // 小窗口/接近满上下文：只保留固定 4096 余量，且 room < 32768 时使用较小 room。
  expect(clampMaxTokensToContext(40_000, 10_000, 384_000)).toBe(25_904);
  expect(clampMaxTokensToContext(10_000, 5_000, 16_384)).toBe(904);
  // 输入已超出窗口：仍返回至少 1，交由上游/压缩处理。
  expect(clampMaxTokensToContext(1000, 5000, 8192)).toBe(1);
  // 显式小于 1 的 maxTokens 回落默认值。
  expect(clampMaxTokensToContext(100_000, 1000, 0)).toBe(DEFAULT_MAX_TOKENS);
});
