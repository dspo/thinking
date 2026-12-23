// OpenCode Go 订阅用量（仅 Go 订阅）：GET {console web 源}/zen/go/v1/usage
//（上游 UsageLimits.readGo：端点与推理端点不同源——console 凭证 metadata.server
// 的 origin，console.opencode.ai 形状按上游同款改写为 opencode.ai/console）。
// 头 Authorization: Bearer <key> + x-opencode-org-id: <metadata.orgID>（缺头 403
// "Workspace access denied"）→ {"usage":{"rolling":{...},"weekly":{...},"monthly":{...}}}
// 401 = 无有效 key；403 = 该 workspace 无 Go 配额（未订阅，上游同口径）。
// 事件经 engine:runtime.emit 外发：
//   emit("opencode_usage", {ok:true, usage:{rolling,weekly,monthly}})
//   emit("opencode_usage", {ok:false, error:"..."})
// 触发点：agent_end 后（仅当前 activeRoute 属 opencode-go 且已登录）、登录成功后、命令触发。
import { fetch } from "engine:net";
import { createAbortController, emit } from "engine:runtime";
import type { AbortSignal } from "engine:runtime";
import type { ModelRoute } from "../../router.js";
import { consoleWebOriginFor } from "./console.js";
import { ensureFresh, getCredential, hasCredential, readCredentialEntry } from "./auth_store.js";
import { register } from "../inflight.js";

export const OPENCODE_GO_PROVIDER = "opencode-go";

export interface GoUsageWindow {
  status?: string;
  percent?: number;
  resetsAt?: string;
  [key: string]: unknown;
}

export interface GoUsage {
  rolling?: GoUsageWindow;
  weekly?: GoUsageWindow;
  monthly?: GoUsageWindow;
}

export type GoUsageResult =
  | { ok: true; usage: GoUsage }
  | { ok: false; error: string; status?: number };

function cfg(): Record<string, string | undefined> {
  return (globalThis as { __config?: Record<string, string | undefined> }).__config ?? {};
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function normalizeWindow(raw: unknown): GoUsageWindow | undefined {
  if (!isRecord(raw)) return undefined;
  const out: GoUsageWindow = {};
  if (typeof raw.status === "string") out.status = raw.status;
  if (typeof raw.percent === "number" && Number.isFinite(raw.percent)) out.percent = raw.percent;
  if (typeof raw.resetsAt === "string") out.resetsAt = raw.resetsAt;
  return Object.keys(out).length > 0 ? out : undefined;
}

interface GoUsageCredential {
  apiKey: string;
  /** 凭证 server（console 形状或已改写形状皆可；决定用量端点 origin）。 */
  server?: string;
  /** Console workspace id（凭证 metadata.orgID；缺省不发 org 头 → 403）。 */
  orgId?: string;
}

/** 拉取 Go 用量（纯 fetch，不 emit；错误分类为稳定字符串）。 */
export async function fetchGoUsage(
  credential: GoUsageCredential,
  opts: { signal?: AbortSignal } = {},
): Promise<GoUsageResult> {
  const apiKey = credential.apiKey;
  if (apiKey.trim() === "") return { ok: false, error: "no_credential" };
  const headers = [
    "accept: application/json",
    "authorization: Bearer " + apiKey,
  ];
  if (credential.orgId !== undefined && credential.orgId !== "") {
    headers.push("x-opencode-org-id: " + credential.orgId);
  }
  const req: Parameters<typeof fetch>[0] = {
    url: consoleWebOriginFor(credential.server) + "/zen/go/v1/usage",
    method: "GET",
    headers,
  };
  if (opts.signal !== undefined) req.signal = opts.signal;
  let status = 0;
  let body = "";
  try {
    const res = await fetch(req);
    status = res.status;
    body = res.body;
  } catch (e) {
    const name = e instanceof Error ? e.name : "";
    const code = (e as { code?: unknown } | null)?.code;
    if (name === "AbortError" || code === "aborted") return { ok: false, error: "aborted" };
    return { ok: false, error: "network_error" };
  }
  let json: unknown;
  if (body.trim() !== "") {
    try {
      json = JSON.parse(body);
    } catch {
      json = undefined;
    }
  }
  if (status === 401) return { ok: false, error: "unauthorized", status };
  if (status === 403) {
    // 上游同口径：Go 403 = 该 workspace 不在 Go 订阅内（无配额可展示），统一
    // 归为 no_subscription（含缺 x-opencode-org-id 头的 Workspace access denied）。
    return { ok: false, error: "no_subscription", status };
  }
  if (status < 200 || status >= 300) {
    return { ok: false, error: "http_" + status, status };
  }
  const rawUsage = isRecord(json) && isRecord(json.usage) ? json.usage : (isRecord(json) ? json : {});
  const usage: GoUsage = {};
  const rolling = normalizeWindow(rawUsage.rolling);
  const weekly = normalizeWindow(rawUsage.weekly);
  const monthly = normalizeWindow(rawUsage.monthly);
  if (rolling !== undefined) usage.rolling = rolling;
  if (weekly !== undefined) usage.weekly = weekly;
  if (monthly !== undefined) usage.monthly = monthly;
  return { ok: true, usage };
}

export interface RefreshGoUsageOptions {
  /** providerId（默认 opencode-go；未来其它 Go 订阅型 provider 同口径）。 */
  providerId?: string;
  /** baseUrl 覆盖（测试）。 */
  baseUrl?: string;
  signal?: AbortSignal;
  /** true 时要求 modelKey 属 go 模型；否则 emit not_go_model 并不请求。 */
  requireGoModel?: boolean;
  modelKey?: string;
}

/** 当前模型键是否属 OpenCode Go（opencode-go/<model>）。 */
export function isGoModelKey(modelKey: unknown): boolean {
  return typeof modelKey === "string" && modelKey.startsWith(OPENCODE_GO_PROVIDER + "/");
}

/**
 * 刷新一次 Go 用量并 emit("opencode_usage", ...)。无凭证/非 go 模型 emit ok:false；
 * ensureFresh 负责近过期 oauth 刷新（失败时回落当前 token，最终由 401 暴露）。
 */
export function refreshGoUsageAndEmit(
  options: RefreshGoUsageOptions = {},
): Promise<GoUsageResult> {
  const controller = options.signal === undefined ? createAbortController() : null;
  const signal = options.signal ?? controller!.signal;
  const task = refreshGoUsageAndEmitInner(options, signal);
  return register(task, controller !== null ? () => controller.abort() : undefined);
}

async function refreshGoUsageAndEmitInner(
  options: RefreshGoUsageOptions,
  signal: AbortSignal,
): Promise<GoUsageResult> {
  const providerId = options.providerId ?? OPENCODE_GO_PROVIDER;
  if (options.requireGoModel === true && !isGoModelKey(options.modelKey)) {
    const result: GoUsageResult = { ok: false, error: "not_go_model" };
    emit("opencode_usage", result);
    return result;
  }
  if (!hasCredential(providerId)) {
    const result: GoUsageResult = { ok: false, error: "no_credential" };
    emit("opencode_usage", result);
    return result;
  }
  let key: string | null = null;
  try {
    key = await ensureFresh(providerId, { signal });
  } catch {
    key = getCredential(providerId);
  }
  if (signal.aborted) return { ok: false, error: "aborted" };
  if (key === null || key === "") {
    const result: GoUsageResult = { ok: false, error: "no_credential" };
    emit("opencode_usage", result);
    return result;
  }
  // 凭证条目带 server/orgId：用量端点 origin 与 workspace 头由此决定。
  const entry = readCredentialEntry(providerId);
  const entryRecord = entry !== null && entry.type === "oauth" ? entry : null;
  const configuredBase =
    typeof options.baseUrl === "string" && options.baseUrl.trim() !== ""
      ? options.baseUrl.trim()
      : undefined;
  const server = configuredBase ??
    (typeof entryRecord?.server === "string" ? entryRecord.server : undefined);
  const orgId = typeof entryRecord?.orgId === "string" ? entryRecord.orgId : undefined;
  const result = await fetchGoUsage(
    {
      apiKey: key,
      ...(server !== undefined && server !== "" ? { server } : {}),
      ...(orgId !== undefined && orgId !== "" ? { orgId } : {}),
    },
    { signal },
  );
  if (signal.aborted || (!result.ok && result.error === "aborted")) {
    return { ok: false, error: "aborted" };
  }
  if (result.ok) emit("opencode_usage", { ok: true, usage: result.usage });
  else emit("opencode_usage", { ok: false, error: result.error });
  return result;
}

/** activeRoute 是否属 opencode-go 路由。 */
export function isGoRoute(route: ModelRoute | null | undefined): boolean {
  if (route === null || route === undefined) return false;
  return route.credential === OPENCODE_GO_PROVIDER;
}

/**
 * agent_end 后钩子：仅当当前 activeRoute 属 opencode-go 且已登录时刷新用量并 emit；
 * 未登录/其它 provider → no-op（绝不无谓 emit no_credential）。
 */
export async function maybeRefreshGoUsageAfterAgentEnd(
  route: ModelRoute | null | undefined,
): Promise<void> {
  if (!isGoRoute(route)) return;
  if (!hasCredential(OPENCODE_GO_PROVIDER)) return;
  try {
    await refreshGoUsageAndEmit({ providerId: OPENCODE_GO_PROVIDER });
  } catch {
    // 用量是观测面，失败不阻断 run 收尾
  }
}