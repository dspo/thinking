// 重试分类与退避（extensions.md §4）。
export interface RetryPolicy {
  maxRetries: number;
  baseDelayMs: number;
  maxDelayMs: number;
  jitter: boolean;
}

export const DEFAULT_RETRY_POLICY: RetryPolicy = {
  maxRetries: 5,
  baseDelayMs: 1000,
  maxDelayMs: 30000,
  jitter: true,
};

export type ErrorClass = "retryable" | "overflow" | "fatal";

export const STREAMED_OUTPUT_NOT_RETRIED = "STREAMED_OUTPUT_NOT_RETRIED";

const PROVIDER_CODE_CLASS: Record<string, ErrorClass> = {
  insufficient_quota: "fatal",
  context_length_exceeded: "overflow",
  rate_limit_exceeded: "retryable",
  server_error: "retryable",
  invalid_api_key: "fatal",
  account_deactivated: "fatal",
  overloaded_error: "retryable",
  rate_limit_error: "retryable",
  api_error: "retryable",
  authentication_error: "fatal",
  permission_error: "fatal",
  not_found_error: "fatal",
  "1308": "fatal",
};

const OVERFLOW_PATTERNS: RegExp[] = [
  /context[ _-]?(window|length)/i,
  /maximum context/i,
  /prompt is too long/i,
  /prompt[ _-]?too[ _-]?long/i,
  /context length exceeded/i,
  /token limit (exceeded|reached)/i,
  /too many tokens/i,
  /\bcontext\b[^.]{0,40}\b(exceed(ed|s)?|limit|too long|overflow)\b/i,
];

const RETRYABLE_STATUS = new Set([408, 409, 425, 429, 500, 502, 503, 504]);
const RETRYABLE_NETWORK_TYPES = new Set([
  "timeout",
  "network",
  "connection",
  "curl",
  "llm_error",
  "http_transport",
]);

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function collectBodyCodes(errorBody: unknown): string[] {
  const codes: string[] = [];
  let body: unknown = errorBody;
  if (typeof errorBody === "string") {
    try {
      body = JSON.parse(errorBody);
    } catch {
      return codes;
    }
  }
  if (!isRecord(body)) return codes;
  const push = (value: unknown): void => {
    if (typeof value === "string" && value !== "") codes.push(value.toLowerCase());
    else if (typeof value === "number" && Number.isFinite(value)) codes.push(String(value));
  };
  push(body.code);
  push(body.type);
  const error = body.error;
  if (isRecord(error)) {
    push(error.code);
    push(error.type);
  }
  return codes;
}

export function classifyError(
  message: string,
  status?: number,
  errorType?: string,
  errorBody?: unknown,
): ErrorClass {
  const candidates = [...collectBodyCodes(errorBody)];
  if (typeof errorType === "string" && errorType !== "") candidates.push(errorType.toLowerCase());
  for (const candidate of candidates) {
    const mapped = PROVIDER_CODE_CLASS[candidate];
    if (mapped !== undefined) return mapped;
  }
  const text = `${message} ${typeof errorBody === "string" ? errorBody : ""}`;
  for (const pattern of OVERFLOW_PATTERNS) {
    if (pattern.test(text)) return "overflow";
  }
  if (typeof status === "number" && Number.isFinite(status)) {
    if (RETRYABLE_STATUS.has(status)) return "retryable";
    if (status >= 400 && status < 500) return "fatal";
    if (status >= 200 && status < 300) return "fatal";
    return "fatal";
  }
  const typeLower = typeof errorType === "string" ? errorType.toLowerCase() : "";
  if (RETRYABLE_NETWORK_TYPES.has(typeLower)) return "retryable";
  if (/timeout|timed out|connection|network|econn|etimedout|socket|resolve|dns|tls|curl|transport/i.test(message)) {
    return "retryable";
  }
  return "fatal";
}

export function retryDelayMs(
  attempt: number,
  policy: RetryPolicy = DEFAULT_RETRY_POLICY,
  random: () => number = Math.random,
): number {
  const exponent = Math.max(0, Math.floor(attempt));
  const base = Math.min(policy.maxDelayMs, policy.baseDelayMs * Math.pow(2, exponent));
  if (!policy.jitter) return Math.max(0, Math.floor(base));
  const factor = 0.75 + Math.max(0, Math.min(1, random())) * 0.5;
  return Math.max(0, Math.min(policy.maxDelayMs, Math.floor(base * factor)));
}

export function streamedOutputErrorMessage(error: string): string {
  return `${STREAMED_OUTPUT_NOT_RETRIED}: ${error}`;
}
