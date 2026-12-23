// engine:net Bun 测试垫片：可注入 handler（零真实网络），否则回落 Bun fetch。
import { abortError } from "./runtime.ts";

export interface NetRequest {
  url: string;
  method?: string;
  headers?: string[];
  body?: string;
  signal?: { readonly aborted: boolean; addEventListener(type: "abort", fn: () => void): void };
}

export interface NetResponse {
  status: number;
  headers: Record<string, string>;
  body: string;
}

export interface MockResponse {
  status?: number;
  headers?: Record<string, string>;
  body?: string;
}

export type NetHandler = (req: NetRequest) => MockResponse | Promise<MockResponse>;

let handler: NetHandler | null = null;

export function setNetHandler(h: NetHandler | null): void {
  handler = h;
}

const requests: NetRequest[] = [];
(globalThis as { __netRequests?: NetRequest[] }).__netRequests = requests;

export function netRequests(): NetRequest[] {
  return requests;
}

export function clearNetRequests(): void {
  requests.length = 0;
}

function isAborted(signal: NetRequest["signal"]): boolean {
  return signal !== undefined && signal.aborted;
}

export async function fetch(req: NetRequest): Promise<NetResponse> {
  requests.push(req);
  if (isAborted(req.signal)) throw abortError();
  if (handler !== null) {
    const res = await handler(req);
    return {
      status: res.status ?? 200,
      headers: res.headers ?? {},
      body: res.body ?? "",
    };
  }
  const headers: Record<string, string> = {};
  for (const line of req.headers ?? []) {
    const idx = line.indexOf(":");
    if (idx <= 0) continue;
    headers[line.slice(0, idx).trim()] = line.slice(idx + 1).trim();
  }
  const ctrl = new AbortController();
  req.signal?.addEventListener("abort", () => ctrl.abort());
  try {
    const res = await globalThis.fetch(req.url, {
      method: req.method ?? (req.body !== undefined ? "POST" : "GET"),
      headers,
      body: req.body,
      signal: ctrl.signal,
    });
    const outHeaders: Record<string, string> = {};
    res.headers.forEach((value, key) => {
      outHeaders[key.toLowerCase()] = value;
    });
    return { status: res.status, headers: outHeaders, body: await res.text() };
  } catch (e) {
    if (isAborted(req.signal)) throw abortError();
    throw e instanceof Error ? e : new Error(String(e));
  }
}
