import { describe, expect, test } from "bun:test";
import {
  classifyError,
  DEFAULT_RETRY_POLICY,
  retryDelayMs,
  STREAMED_OUTPUT_NOT_RETRIED,
  streamedOutputErrorMessage,
} from "../../extensions/generation/src/resilience.ts";

describe("resilience classification", () => {
  test("业务码表优先于 HTTP 状态且大小写不敏感", () => {
    expect(DEFAULT_RETRY_POLICY).toEqual({ maxRetries: 5, baseDelayMs: 1000, maxDelayMs: 30000, jitter: true });
    expect(classifyError("quota", 429, undefined, { error: { code: "INSUFFICIENT_QUOTA" } })).toBe("fatal");
    expect(classifyError("too long", 400, "context_length_exceeded", undefined)).toBe("overflow");
    expect(classifyError("rate", 400, "rate_limit_exceeded", undefined)).toBe("retryable");
    expect(classifyError("server", 503, "server_error", undefined)).toBe("retryable");
    expect(classifyError("bad key", 401, "invalid_api_key", undefined)).toBe("fatal");
    expect(classifyError("deactivated", 403, "account_deactivated", undefined)).toBe("fatal");
    expect(classifyError("overloaded", undefined, "overloaded_error", undefined)).toBe("retryable");
    expect(classifyError("rate limit", undefined, "rate_limit_error", undefined)).toBe("retryable");
    expect(classifyError("api", undefined, "api_error", undefined)).toBe("retryable");
    expect(classifyError("auth", undefined, "authentication_error", undefined)).toBe("fatal");
    expect(classifyError("perm", undefined, "permission_error", undefined)).toBe("fatal");
    expect(classifyError("missing", undefined, "not_found_error", undefined)).toBe("fatal");
    expect(classifyError("zai", undefined, undefined, { error: { code: 1308 } })).toBe("fatal");
  });

  test("overflow 文案正则兜底与未知业务码忽略", () => {
    expect(classifyError("This model's maximum context length is 8192 tokens")).toBe("overflow");
    expect(classifyError("prompt is too long: 200000 tokens", 400)).toBe("overflow");
    expect(classifyError("context length exceeded", 400)).toBe("overflow");
    expect(classifyError("token limit reached", 400)).toBe("overflow");
    expect(classifyError("too many tokens", 400)).toBe("overflow");
    expect(classifyError("the context is fine here", 400)).toBe("fatal");
    expect(classifyError("bad request", 400, "unknown_code")).toBe("fatal");
  });

  test("HTTP 状态与网络错误分类", () => {
    for (const status of [408, 409, 425, 429, 500, 502, 503, 504]) {
      expect(classifyError("x", status)).toBe("retryable");
    }
    expect(classifyError("bad", 400)).toBe("fatal");
    expect(classifyError("unauthorized", 401)).toBe("fatal");
    expect(classifyError("forbidden", 403)).toBe("fatal");
    expect(classifyError("not found", 404)).toBe("fatal");
    expect(classifyError("unknown", 418)).toBe("fatal");
    expect(classifyError("operation timed out")).toBe("retryable");
    expect(classifyError("curl: connection reset")).toBe("retryable");
    expect(classifyError("ECONNREFUSED")).toBe("retryable");
    expect(classifyError("weird error", undefined, "timeout")).toBe("retryable");
    expect(classifyError("weird error")).toBe("fatal");
  });
});

describe("resilience backoff", () => {
  test("指数退避/上限/抖动边界", () => {
    const noJitter = { ...DEFAULT_RETRY_POLICY, jitter: false };
    expect(retryDelayMs(0, noJitter)).toBe(1000);
    expect(retryDelayMs(1, noJitter)).toBe(2000);
    expect(retryDelayMs(3, noJitter)).toBe(8000);
    expect(retryDelayMs(5, noJitter)).toBe(30000);
    expect(retryDelayMs(20, noJitter)).toBe(30000);
    expect(retryDelayMs(2, DEFAULT_RETRY_POLICY, () => 0)).toBe(3000);
    expect(retryDelayMs(2, DEFAULT_RETRY_POLICY, () => 1)).toBe(5000);
    expect(retryDelayMs(5, DEFAULT_RETRY_POLICY, () => 1)).toBe(30000);
    expect(retryDelayMs(0, DEFAULT_RETRY_POLICY, () => 0.5)).toBe(1000);
  });

  test("streamedOutput 错误前缀", () => {
    expect(STREAMED_OUTPUT_NOT_RETRIED).toBe("STREAMED_OUTPUT_NOT_RETRIED");
    expect(streamedOutputErrorMessage("Overloaded")).toBe("STREAMED_OUTPUT_NOT_RETRIED: Overloaded");
  });
});
