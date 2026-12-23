// OpenCode Console HTTP 客户端（业务层；provider: opencode-go / opencode）。
// 机制原语只用 engine:net.fetch + engine:runtime（timer/now）；本模块只做 Console API
// 协议（OAuth device grant / refresh / 用户与组织），不触持久化与事件。
// 安全：access/refresh token 只经返回值在调用方内存流转，绝不写日志/事件。
// （登录态远端目录未接入：不拉 /api/config，不发无用鉴权请求。）
//
// Console API 事实（上游已核实）：
//   POST {console}/auth/device/code  body {client_id:"opencode-cli"}
//   POST {console}/auth/device/token device_code / refresh_token 两种 grant_type
//   GET  {console}/api/user          (Bearer access_token)
//   GET  {console}/api/orgs          (Bearer access_token)
import { fetch } from "engine:net";
import type { NetResponse } from "engine:net";
import { clearTimeout, now, setTimeout } from "engine:runtime";
import type { AbortSignal } from "engine:runtime";

/** OAuth device grant 公开客户端 id（与 opencode 生态互通）。 */
export const OPENCODE_CLIENT_ID = "opencode-cli";
/** Console 缺省基址（cfg.opencodeConsoleBase 可覆盖，测试指向本地 mock）。 */
export const DEFAULT_CONSOLE_BASE = "https://console.opencode.ai";
/**
 * Console web 源（验证页所在）：console.opencode.ai 是 API 别名，301 保路径跳
 * opencode.ai——实测 `/console/device` 在 opencode.ai 200、跳转后双路径 404。
 */
export const DEFAULT_CONSOLE_WEB_BASE = "https://opencode.ai";
export const DEVICE_GRANT_TYPE = "urn:ietf:params:oauth:grant-type:device_code";

export interface ConsoleOptions {
  /** 覆盖基址（缺省读 cfg.opencodeConsoleBase / DEFAULT_CONSOLE_BASE）。 */
  baseUrl?: string;
  /** 可取消信号（取消时所有等待中的请求/轮询立即 reject AbortError）。 */
  signal?: AbortSignal;
}

export interface DeviceCodeResponse {
  deviceCode: string;
  userCode: string;
  /** 完整验证 URL（verification_uri_complete；缺失时回落 verification_uri）。 */
  verificationUri: string;
  verificationUriComplete: string;
  /** 设备码有效期秒数。 */
  expiresIn: number;
  /** 轮询间隔秒数。 */
  interval: number;
}

export interface TokenGrant {
  accessToken: string;
  refreshToken: string;
  /** 新 token 有效期秒数。 */
  expiresIn: number;
}

export interface ConsoleUser {
  id: string;
  email: string;
}

export interface ConsoleOrg {
  id: string;
  name: string;
}

export interface PollDeviceTokenOptions extends ConsoleOptions {
  /** 初始轮询间隔毫秒（缺省 5000；来自 deviceAuthorize.interval * 1000）。 */
  intervalMs?: number;
  /** 设备码过期时刻（毫秒；缺省 now + 10min）。 */
  expiresAt?: number;
}

/** 携带稳定错误码的 Error（AbortError 的 name 与引擎 fetch 一致）。 */
export interface ConsoleError extends Error {
  code: string;
  status?: number;
}

function cfg(): Record<string, string | undefined> {
  return (globalThis as { __config?: Record<string, string | undefined> }).__config ?? {};
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function asString(value: unknown): string {
  return typeof value === "string" ? value : "";
}

function asNumber(value: unknown): number | undefined {
  return typeof value === "number" && Number.isFinite(value) ? value : undefined;
}

function errorText(e: unknown): string {
  return e instanceof Error ? e.message : String(e);
}

function makeError(message: string, code: string, status?: number, name = "ConsoleError"): ConsoleError {
  const err = new Error(message) as ConsoleError;
  err.name = name;
  err.code = code;
  if (status !== undefined) err.status = status;
  return err;
}

export function abortError(): ConsoleError {
  return makeError("aborted", "aborted", undefined, "AbortError");
}

export function isAbortError(e: unknown): boolean {
  if (!(e instanceof Error)) return false;
  if (e.name === "AbortError") return true;
  const code = (e as { code?: unknown }).code;
  return code === "aborted";
}

/** 当前 Console 基址（去尾斜杠；空配置回落官方基址）。 */
export function consoleBaseUrl(override?: string): string {
  const raw = override !== undefined ? override : (cfg().opencodeConsoleBase ?? "");
  const base = raw.trim() !== "" ? raw.trim() : DEFAULT_CONSOLE_BASE;
  return base.replace(/\/+$/, "");
}

/** Console 服务器缺省（上游 ConsoleAccess.defaultServer：console web 页根）。 */
export const DEFAULT_CONSOLE_SERVER = "https://opencode.ai/console";

/**
 * 凭证 server 归一（上游 ConsoleAccess.server 同款）：metadata.server 缺省回落
 * DEFAULT_CONSOLE_SERVER；2026-08 前凭证存的 console.opencode.ai 已退役（301 保
 * 路径映射到缺省服务器），改写之，让老凭证不重连。
 */
export function consoleServerFor(server?: string): string {
  const raw = typeof server === "string" ? server.trim() : "";
  const resolved = raw !== "" ? raw : DEFAULT_CONSOLE_SERVER;
  return resolved.replace(/^https:\/\/console\.opencode\.ai(?=\/|$)/, DEFAULT_CONSOLE_SERVER);
}

/** Console web 源（origin）：Go 用量等与 Console 同源不同路径的端点用。引擎沙箱无 URL 全局，手解析。 */
export function consoleWebOriginFor(server?: string): string {
  const match = /^([a-z][a-z0-9+.-]*:\/\/[^/?#]+)/i.exec(consoleServerFor(server));
  return match !== null ? match[1] : "https://opencode.ai";
}

/**
 * 相对验证路径对基址解析（OpenCode Console 实测返回路径形 verification_uri：
 * "/console/device?user_code=…&client_id=opencode-cli"，RFC 8628 允许；宿主/QML
 * 白名单只认完整 https URL，故此处统一补全为完整 URL）。`/console/…` 是 web 页
 * 路径，对 web 源（opencode.ai）解析——对 API 别名解析会得到 301 后双路径 404；
 * 其它相对路径仍对 API 基址解析。绝对 URL / 空值原样返回。
 */
function resolveVerificationUri(raw: string, base: string): string {
  const uri = raw.trim();
  if (uri === "" || /^https?:\/\//i.test(uri)) return uri;
  if (!uri.startsWith("/")) return uri;
  const origin = uri.startsWith("/console/") ? DEFAULT_CONSOLE_WEB_BASE : base;
  return origin + uri;
}

interface HttpResult {
  status: number;
  headers: Record<string, string>;
  text: string;
  json: unknown;
}

async function requestJson(
  method: string,
  url: string,
  opts: { headers?: string[]; body?: string; signal?: AbortSignal },
): Promise<HttpResult> {
  const headers = [...(opts.headers ?? [])];
  const hasContentType = headers.some((h) => h.toLowerCase().startsWith("content-type:"));
  if (opts.body !== undefined && !hasContentType) {
    headers.push("content-type: application/json");
  }
  const req: Parameters<typeof fetch>[0] = { url, method, headers };
  if (opts.body !== undefined) req.body = opts.body;
  if (opts.signal !== undefined) req.signal = opts.signal;
  let res: NetResponse;
  try {
    res = await fetch(req);
  } catch (e) {
    if (isAbortError(e)) throw abortError();
    throw makeError("console request failed: " + errorText(e), "network_error");
  }
  let json: unknown;
  if (res.body.trim() !== "") {
    try {
      json = JSON.parse(res.body);
    } catch {
      json = undefined;
    }
  }
  return { status: res.status, headers: res.headers, text: res.body, json };
}

function parseTokenGrant(json: unknown, fallbackRefresh: string): TokenGrant | null {
  if (!isRecord(json)) return null;
  const accessToken = asString(json.access_token);
  if (accessToken === "") return null;
  const refreshToken = asString(json.refresh_token) || fallbackRefresh;
  const expiresIn = asNumber(json.expires_in);
  return {
    accessToken,
    refreshToken,
    expiresIn: expiresIn !== undefined && expiresIn > 0 ? expiresIn : 3600,
  };
}

function errorCodeOf(json: unknown): string {
  if (!isRecord(json)) return "";
  const err = json.error;
  if (typeof err === "string") return err;
  if (isRecord(err)) return asString(err.type) || asString(err.code);
  return "";
}

function delay(ms: number, signal?: AbortSignal): Promise<void> {
  if (signal !== undefined && signal.aborted) return Promise.reject(abortError());
  if (ms <= 0) return Promise.resolve();
  return new Promise<void>((resolve, reject) => {
    let settled = false;
    const handle = setTimeout(() => {
      if (settled) return;
      settled = true;
      resolve();
    }, ms);
    if (signal !== undefined) {
      signal.addEventListener("abort", () => {
        if (settled) return;
        settled = true;
        clearTimeout(handle);
        reject(abortError());
      });
    }
  });
}

/** 申请 device code（POST /auth/device/code）。 */
export async function deviceAuthorize(opts: ConsoleOptions = {}): Promise<DeviceCodeResponse> {
  const base = consoleBaseUrl(opts.baseUrl);
  const res = await requestJson("POST", base + "/auth/device/code", {
    headers: ["accept: application/json"],
    body: JSON.stringify({ client_id: OPENCODE_CLIENT_ID }),
    ...(opts.signal !== undefined ? { signal: opts.signal } : {}),
  });
  if (res.status < 200 || res.status >= 300) {
    throw makeError("device authorize failed: http_" + res.status, "http_" + res.status, res.status);
  }
  const json = isRecord(res.json) ? res.json : {};
  const deviceCode = asString(json.device_code);
  const userCode = asString(json.user_code);
  const verificationUri = resolveVerificationUri(asString(json.verification_uri), base);
  const verificationUriComplete =
    resolveVerificationUri(asString(json.verification_uri_complete), base) || verificationUri;
  if (deviceCode === "" || userCode === "") {
    throw makeError("device authorize response missing device_code/user_code", "protocol_error");
  }
  const expires = asNumber(json.expires_in);
  const interval = asNumber(json.interval);
  return {
    deviceCode,
    userCode,
    verificationUri,
    verificationUriComplete,
    expiresIn: expires !== undefined && expires > 0 ? expires : 600,
    interval: interval !== undefined && interval >= 0 ? interval : 5,
  };
}

/**
 * 轮询 device token 直至成功 / 终态错误 / 过期 / 取消。
 * 语义：HTTP 400 + authorization_pending → 同 interval 继续；slow_down → interval +5s；
 * 其它 error / 过期 / 取消 → reject（带稳定 code）。
 */
export async function pollDeviceToken(
  deviceCode: string,
  opts: PollDeviceTokenOptions = {},
): Promise<TokenGrant> {
  const base = consoleBaseUrl(opts.baseUrl);
  const signal = opts.signal;
  let intervalMs = opts.intervalMs !== undefined && opts.intervalMs >= 0 ? opts.intervalMs : 5000;
  const expiresAt = opts.expiresAt !== undefined ? opts.expiresAt : now() + 600_000;
  const body = JSON.stringify({
    grant_type: DEVICE_GRANT_TYPE,
    device_code: deviceCode,
    client_id: OPENCODE_CLIENT_ID,
  });
  for (;;) {
    if (signal !== undefined && signal.aborted) throw abortError();
    if (now() >= expiresAt) throw makeError("device code expired", "expired_token");
    const res = await requestJson("POST", base + "/auth/device/token", {
      headers: ["accept: application/json"],
      body,
      ...(signal !== undefined ? { signal } : {}),
    });
    if (res.status === 200) {
      const grant = parseTokenGrant(res.json, "");
      if (grant !== null) return grant;
      throw makeError("device token response missing access_token", "protocol_error");
    }
    const errCode = errorCodeOf(res.json);
    if (errCode === "authorization_pending") {
      await delay(intervalMs, signal);
      continue;
    }
    if (errCode === "slow_down") {
      intervalMs += 5000;
      await delay(intervalMs, signal);
      continue;
    }
    if (res.status >= 500 || res.status === 429) {
      await delay(intervalMs, signal);
      continue;
    }
    if (errCode === "expired_token") throw makeError("device code expired", "expired_token");
    const code = errCode !== "" ? errCode : "http_" + res.status;
    throw makeError("device token error: " + code, code, res.status);
  }
}

/** 用 refresh_token 刷新 access token（POST /auth/device/token）。 */
export async function refreshToken(refresh: string, opts: ConsoleOptions = {}): Promise<TokenGrant> {
  if (refresh === "") throw makeError("missing refresh token", "no_refresh_token");
  const base = consoleBaseUrl(opts.baseUrl);
  const res = await requestJson("POST", base + "/auth/device/token", {
    headers: ["accept: application/json"],
    body: JSON.stringify({
      grant_type: "refresh_token",
      refresh_token: refresh,
      client_id: OPENCODE_CLIENT_ID,
    }),
    ...(opts.signal !== undefined ? { signal: opts.signal } : {}),
  });
  if (res.status < 200 || res.status >= 300) {
    const errCode = errorCodeOf(res.json);
    const code = errCode !== "" ? errCode : "http_" + res.status;
    throw makeError("token refresh failed: " + code, code, res.status);
  }
  const grant = parseTokenGrant(res.json, refresh);
  if (grant === null) throw makeError("token refresh response missing access_token", "protocol_error");
  return grant;
}

/** 账号信息（GET /api/user；非 2xx/坏形状 → null）。 */
export async function fetchUser(
  accessToken: string,
  opts: ConsoleOptions = {},
): Promise<ConsoleUser | null> {
  if (accessToken === "") return null;
  const base = consoleBaseUrl(opts.baseUrl);
  const res = await requestJson("GET", base + "/api/user", {
    headers: ["accept: application/json", "authorization: Bearer " + accessToken],
    ...(opts.signal !== undefined ? { signal: opts.signal } : {}),
  });
  if (res.status < 200 || res.status >= 300 || !isRecord(res.json)) return null;
  return { id: asString(res.json.id), email: asString(res.json.email) };
}

/** 组织列表（GET /api/orgs；非 2xx/坏形状 → []）。 */
export async function fetchOrgs(
  accessToken: string,
  opts: ConsoleOptions = {},
): Promise<ConsoleOrg[]> {
  if (accessToken === "") return [];
  const base = consoleBaseUrl(opts.baseUrl);
  const res = await requestJson("GET", base + "/api/orgs", {
    headers: ["accept: application/json", "authorization: Bearer " + accessToken],
    ...(opts.signal !== undefined ? { signal: opts.signal } : {}),
  });
  if (res.status < 200 || res.status >= 300 || !Array.isArray(res.json)) return [];
  const orgs: ConsoleOrg[] = [];
  for (const raw of res.json) {
    if (!isRecord(raw)) continue;
    const id = asString(raw.id);
    const name = asString(raw.name);
    if (id === "" && name === "") continue;
    orgs.push({ id, name });
  }
  return orgs;
}

/** 取 name 字典序第一个组织（同 name 按 id 定序；无组织 → null）。 */
export function pickPrimaryOrg(orgs: readonly ConsoleOrg[]): ConsoleOrg | null {
  if (orgs.length === 0) return null;
  let best = orgs[0];
  for (const org of orgs.slice(1)) {
    if (org.name < best.name || (org.name === best.name && org.id < best.id)) best = org;
  }
  return best;
}
