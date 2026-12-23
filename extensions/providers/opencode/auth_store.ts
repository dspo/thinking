// OpenCode 凭证存储（业务层）：与 opencode v2 CLI 原生互通——凭证真源是 opencode 的
// SQLite 凭证库（opencode.db credential 表，宿主经 GrantedStore 授予、引擎经
// engine:granted readStore/writeStore 读写；行模型见 harness granted_store.h）。
//
// 两层形状：
//   内部条目（本模块对全部消费方的形状，同 opencode v1 auth.json 语义）：
//     {"type":"oauth","access","refresh","expires"(ms,0=签发方未给寿命),"accountId"?,"email"?,"orgId"?,"orgName"?,"server"?,"methodID"?}
//     {"type":"api","key"}
//   库内 value（opencode v2 union，翻译只发生在这里）：
//     oauth → {"type":"oauth","methodID","refresh","access","expires","metadata":{server,accountID,email,orgID,orgName}}
//     key   → {"type":"key","key"}（内部 api 形）
//     external → 库内形无可用密钥材料 → 视为无凭证
//   回写保留：methodID 与 metadata 未知字段（读时暂存内部 unknown 字段
//   opencodeMetadata，写时合并回库内 metadata）；库内无法识别的形状（v2 union 之外）
//   不保留——写时整行覆盖为我们的凭证（opencode v2 无 wellknown 行语义）。
//
// 读取优先级：cfg.opencodeAuthContent（非空 → 解析整份 JSON 文本——内部条目形状，
// 替代库读取；宿主从 env OPENCODE_AUTH_CONTENT 注入）> 凭证库（cfg.opencodeAuthStore
// = 授予寻址名）> cfg.opencodeApiKey 兜底（该 provider 无条目时返回它；适用于
// opencode-go 与 opencode/Zen；宿主从 env OPENCODE_API_KEY 注入）。
//
// 写路径：read-modify-write —— 库读现有条目 → 合并 patch（保留未知字段，如
// methodID）→ 翻译为库内 value 形状 → writeStore 行级 upsert（同集成已有行 UPDATE
// value，否则 INSERT active=1 其余去活；与 opencode CLI 共享同一行，跨进程互通）。
// authContent 视图激活时写仍走库并同步更新内存镜像。库未授予（无 opencodeAuthStore
// 配置）→ 写为 no-op（与旧「无路径」语义一致）；读失败（未授予/库坏）→ 按无凭证
// 处理（回落 apiKey 兜底），不崩溃。
// 安全：key/token 材料绝不出现在日志/事件/模型清单；本模块只提供 getCredential 给请求层。
import { readStore, writeStore } from "engine:granted";
import { now } from "engine:runtime";
import type { AbortSignal } from "engine:runtime";
import { refreshToken } from "./console.js";

export interface OAuthCredential {
  type: "oauth";
  access: string;
  refresh: string;
  expires: number;
  accountId?: string;
  email?: string;
  orgId?: string;
  orgName?: string;
  server?: string;
  [key: string]: unknown;
}

export interface ApiCredential {
  type: "api";
  key: string;
  [key: string]: unknown;
}

export type AuthEntry = OAuthCredential | ApiCredential | Record<string, unknown>;
export type AuthStore = Record<string, unknown>;

export interface OAuthCredentialInput {
  access: string;
  refresh: string;
  expires: number;
  accountId?: string;
  email?: string;
  orgId?: string;
  orgName?: string;
  server?: string;
}

/** 登录表单/注册表用摘要（绝不含 key/token 值）。 */
export interface AuthSummary {
  authed: boolean;
  type?: string;
  email?: string;
  orgName?: string;
}

/** OAuth 距过期不足 5 分钟即刷新（与生态约定一致）。 */
export const REFRESH_MARGIN_MS = 5 * 60 * 1000;

const UNSAFE_KEYS: ReadonlySet<string> = new Set(["__proto__", "constructor", "prototype"]);
// opencodeApiKey env 兜底只适用于 Thinking 源独占的两个 provider。
const API_KEY_FALLBACK_PROVIDERS: ReadonlySet<string> = new Set(["opencode-go", "opencode"]);

// 刷新去重：同 provider 并发 ensureFresh 共享一个在途 Promise（防 refresh_token 轮换竞态）。
const refreshInFlight = new Map<string, Promise<string | null>>();
// opencodeAuthContent 内存镜像：raw 文本变化即重解析；写操作同步更新镜像。
let contentMirror: { raw: string; store: AuthStore } | null = null;

function cfg(): Record<string, string | undefined> {
  return (globalThis as { __config?: Record<string, string | undefined> }).__config ?? {};
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

/** 凭证库授予寻址名（cfg.opencodeAuthStore；空 = 无库面，但 authContent 仍可生效）。 */
function authStoreName(): string {
  const raw = cfg().opencodeAuthStore;
  return typeof raw === "string" ? raw.trim() : "";
}

function authContentRaw(): string {
  const raw = cfg().opencodeAuthContent;
  return typeof raw === "string" ? raw : "";
}

function parseStoreText(text: string): AuthStore {
  let content = text;
  if (content.startsWith("\uFEFF")) content = content.slice(1);
  const trimmed = content.trim();
  if (trimmed === "") return {};
  try {
    const parsed: unknown = JSON.parse(trimmed);
    return isRecord(parsed) ? parsed : {};
  } catch {
    return {};
  }
}

// opencodeAuthContent 启动/变更解析（内存镜像写后原地更新，raw 未变不重解析）。
function currentContentStore(): AuthStore | null {
  const raw = authContentRaw();
  if (raw.trim() === "") return null;
  if (contentMirror === null || contentMirror.raw !== raw) {
    contentMirror = { raw, store: parseStoreText(raw) };
  }
  return contentMirror.store;
}

function apiKeyFallback(providerId: string): string | null {
  if (!API_KEY_FALLBACK_PROVIDERS.has(providerId)) return null;
  const raw = cfg().opencodeApiKey;
  if (typeof raw !== "string") return null;
  const key = raw.trim();
  return key !== "" ? key : null;
}

/** 清空内存镜像（测试/宿主重置用；正常路径无需调用；库读取无缓存、恒取最新）。 */
export function resetAuthStoreCache(): void {
  refreshInFlight.clear();
  contentMirror = null;
}

// ---- 库内 value（opencode v2 形状）⇄ 内部条目翻译 ----

function metadataString(
  metadata: Record<string, unknown>,
  key: string,
): string | undefined {
  const value = metadata[key];
  return typeof value === "string" && value !== "" ? value : undefined;
}

/** 库内 value → 内部条目（methodID 与 metadata 全量暂存，回写时还原；不可用形状 → null）。 */
function entryFromOpencodeValue(value: unknown): AuthEntry | null {
  if (!isRecord(value)) return null;
  if (value.type === "oauth") {
    const access = typeof value.access === "string" ? value.access : "";
    const refresh = typeof value.refresh === "string" ? value.refresh : "";
    if (access === "" && refresh === "") return null;
    const entry: OAuthCredential = {
      type: "oauth",
      access,
      refresh,
      expires: typeof value.expires === "number" && Number.isFinite(value.expires) ? value.expires : 0,
    };
    if (typeof value.methodID === "string" && value.methodID !== "") entry.methodID = value.methodID;
    if (isRecord(value.metadata)) {
      const metadata = value.metadata;
      const accountId = metadataString(metadata, "accountID");
      if (accountId !== undefined) entry.accountId = accountId;
      const email = metadataString(metadata, "email");
      if (email !== undefined) entry.email = email;
      const orgId = metadataString(metadata, "orgID");
      if (orgId !== undefined) entry.orgId = orgId;
      const orgName = metadataString(metadata, "orgName");
      if (orgName !== undefined) entry.orgName = orgName;
      const server = metadataString(metadata, "server");
      if (server !== undefined) entry.server = server;
      // metadata 全量暂存（未知字段回写保留）；写路径消费后从输出剔除。
      entry.opencodeMetadata = metadata;
    }
    return entry;
  }
  if (value.type === "key") {
    const key = typeof value.key === "string" ? value.key : "";
    return key !== "" ? { type: "api", key } : null;
  }
  // external（密钥与续期由库外管理）与未知形状：无本地可用材料。
  return null;
}

/** 内部条目 → 库内 value JSON 文本（形状外无法识别 → null）。 */
function entryToOpencodeValueText(entry: Record<string, unknown>): string | null {
  if (entry.type === "oauth") {
    const methodID =
      typeof entry.methodID === "string" && entry.methodID !== "" ? entry.methodID : "device";
    const metadata: Record<string, string> = {};
    const stringKeys: ReadonlyArray<[string, string]> = [
      ["accountId", "accountID"],
      ["email", "email"],
      ["orgId", "orgID"],
      ["orgName", "orgName"],
      ["server", "server"],
    ];
    for (const [internalKey, externalKey] of stringKeys) {
      const value = entry[internalKey];
      if (typeof value === "string" && value !== "") metadata[externalKey] = value;
    }
    // metadata 未知字段保留（读时暂存 opencodeMetadata；已知字段以其为准）。
    if (isRecord(entry.opencodeMetadata)) {
      for (const [key, value] of Object.entries(entry.opencodeMetadata)) {
        if (metadata[key] === undefined && typeof value === "string" && value !== "") {
          metadata[key] = value;
        }
      }
    }
    const value: Record<string, unknown> = {
      type: "oauth",
      methodID,
      refresh: typeof entry.refresh === "string" ? entry.refresh : "",
      access: typeof entry.access === "string" ? entry.access : "",
      expires: typeof entry.expires === "number" && Number.isFinite(entry.expires) ? entry.expires : 0,
      metadata,
    };
    return JSON.stringify(value);
  }
  if (entry.type === "api") {
    const key = typeof entry.key === "string" ? entry.key : "";
    if (key === "") return null;
    return JSON.stringify({ type: "key", key });
  }
  return null;
}

/** 读库条目（恒取最新，不缓存；库未授予/读失败/无行 → null）。 */
function readEntryFromStore(providerId: string): AuthEntry | null {
  const name = authStoreName();
  if (name === "") return null;
  let text = "";
  try {
    text = readStore(name, providerId);
  } catch {
    return null; // 未授予/库不可读：按无凭证处理（回落 apiKey 兜底），不崩溃
  }
  if (text.trim() === "") return null;
  let parsed: unknown;
  try {
    parsed = JSON.parse(text);
  } catch {
    return null;
  }
  return entryFromOpencodeValue(parsed);
}

// 读路径：authContent（只读视图）优先；否则凭证库；条目缺失时 env API key 兜底。
function readEntryActive(providerId: string): AuthEntry | null {
  const content = currentContentStore();
  if (content !== null) {
    const entry = content[providerId];
    if (isRecord(entry)) return { ...entry } as AuthEntry;
  } else {
    const entry = readEntryFromStore(providerId);
    if (entry !== null) return entry;
  }
  const fallback = apiKeyFallback(providerId);
  if (fallback !== null) return { type: "api", key: fallback };
  return null;
}

/** 读取原始凭证条目副本（未知字段保留；不存在时对 opencode-go/opencode 回落 env API key）。 */
export function readCredentialEntry(providerId: string): AuthEntry | null {
  if (providerId === "" || UNSAFE_KEYS.has(providerId)) return null;
  return readEntryActive(providerId);
}

/** 取可用的 key/token 字符串（oauth→access；api→key；其它/缺失 → null）。 */
export function getCredential(providerId: string): string | null {
  if (providerId === "" || UNSAFE_KEYS.has(providerId)) return null;
  const entry = readCredentialEntry(providerId);
  if (entry === null) return null;
  if (entry.type === "oauth") {
    const access = entry.access;
    return typeof access === "string" && access !== "" ? access : null;
  }
  if (entry.type === "api") {
    const key = entry.key;
    return typeof key === "string" && key !== "" ? key : null;
  }
  return null;
}

/** 是否有可用凭证（oauth 有 access 或 refresh；api 有 key；env API key 兜底算有）。 */
export function hasCredential(providerId: string): boolean {
  return getAuthSummary(providerId).authed;
}

/** 凭证摘要（登录表单 providers 与模型 hasKey 用；不含任何密钥材料）。 */
export function getAuthSummary(providerId: string): AuthSummary {
  const entry = readCredentialEntry(providerId);
  if (entry === null) return { authed: false };
  const type = typeof entry.type === "string" ? entry.type : undefined;
  if (entry.type === "oauth") {
    const access = typeof entry.access === "string" ? entry.access : "";
    const refresh = typeof entry.refresh === "string" ? entry.refresh : "";
    const summary: AuthSummary = { authed: access !== "" || refresh !== "" };
    if (type !== undefined) summary.type = type;
    if (typeof entry.email === "string" && entry.email !== "") summary.email = entry.email;
    if (typeof entry.orgName === "string" && entry.orgName !== "") summary.orgName = entry.orgName;
    return summary;
  }
  if (entry.type === "api") {
    const key = typeof entry.key === "string" ? entry.key : "";
    const summary: AuthSummary = { authed: key !== "" };
    if (type !== undefined) summary.type = type;
    return summary;
  }
  return type !== undefined ? { authed: false, type } : { authed: false };
}

function definedFields(patch: Record<string, unknown>): Record<string, unknown> {
  const out: Record<string, unknown> = {};
  for (const [key, value] of Object.entries(patch)) {
    if (value !== undefined) out[key] = value;
  }
  return out;
}

/**
 * read-modify-write 更新单个 provider 条目：库读现有条目 → 合并 patch（保留该条目
 * 已有未知字段）→ 翻译为库内 value → writeStore 行级 upsert（跨进程与 opencode CLI
 * 互通）。库未授予（无 opencodeAuthStore）→ no-op；authContent 只读视图激活时写仍
 * 走库并同步更新内存镜像（无库名仅内存）。
 */
export function updateCredential(providerId: string, patch: Record<string, unknown>): void {
  if (providerId === "" || UNSAFE_KEYS.has(providerId)) return;
  const name = authStoreName();
  // 库条目为基（不含 env 兜底材料——env 凭证不落库）。
  let existing: Record<string, unknown> = {};
  if (currentContentStore() !== null) {
    const mirrored = (currentContentStore() as AuthStore)[providerId];
    if (isRecord(mirrored)) existing = { ...mirrored };
  } else {
    const entry = readEntryFromStore(providerId);
    if (entry !== null) existing = { ...(entry as Record<string, unknown>) };
  }
  const next = { ...existing, ...definedFields(patch) };
  // 写回前清掉值为 undefined 的键（JSON 会省略；保持内存对象一致）
  for (const key of Object.keys(next)) {
    if (next[key] === undefined) delete next[key];
  }
  const valueText = entryToOpencodeValueText(next);
  if (valueText === null) return;
  if (authContentRaw().trim() !== "" && contentMirror !== null) {
    contentMirror.store = { ...contentMirror.store, [providerId]: next };
  }
  if (name === "") return;
  writeStore(name, providerId, valueText);
}

/** 保存 oauth 凭证（登录成功 / 刷新后写回；保留未知字段）。 */
export function saveOAuthCredential(providerId: string, oauth: OAuthCredentialInput): void {
  const patch: Record<string, unknown> = {
    type: "oauth",
    access: oauth.access,
    refresh: oauth.refresh,
    expires: oauth.expires,
  };
  if (oauth.accountId !== undefined && oauth.accountId !== "") patch.accountId = oauth.accountId;
  if (oauth.email !== undefined && oauth.email !== "") patch.email = oauth.email;
  if (oauth.orgId !== undefined && oauth.orgId !== "") patch.orgId = oauth.orgId;
  if (oauth.orgName !== undefined && oauth.orgName !== "") patch.orgName = oauth.orgName;
  if (oauth.server !== undefined && oauth.server !== "") patch.server = oauth.server;
  updateCredential(providerId, patch);
}

/** 保存 api key 凭证（保留未知字段）。 */
export function saveApiCredential(providerId: string, key: string): void {
  updateCredential(providerId, { type: "api", key });
}

function needsRefresh(expires: unknown): boolean {
  if (typeof expires !== "number" || !Number.isFinite(expires)) return true;
  if (expires === 0) return false; // 上游语义：expires 0 = 签发方未给寿命，不自动刷新
  return expires - now() < REFRESH_MARGIN_MS;
}

export interface EnsureFreshOptions {
  signal?: AbortSignal;
  /** true = 跳过「距过期 < 5min」余量判断，直接 refresh（401 强制刷新重试用）。 */
  force?: boolean;
}

/**
 * 确保 provider 凭证新鲜：oauth 且距过期 < 5min（或 force）→ refresh → 写回库
 *（与 opencode CLI 共享行）。返回当前可用 key/token；无凭证 → null；刷新失败 →
 * reject（调用方可降级用旧 token）。并发调用共享同一在途刷新（refresh_token 轮换
 * 场景不双花/不竞态）。
 */
export function ensureFresh(
  providerId: string,
  opts: EnsureFreshOptions = {},
): Promise<string | null> {
  if (providerId === "" || UNSAFE_KEYS.has(providerId)) return Promise.resolve(null);
  const name = authStoreName();
  if (name === "" && currentContentStore() === null) return Promise.resolve(null);
  const inflightKey = name + "|" + providerId;
  const existing = refreshInFlight.get(inflightKey);
  if (existing !== undefined) {
    if (opts.force !== true) return existing;
    // 强制刷新不共享可能未真正刷新的普通在途任务：等其落定后再强制一次。
    return existing.then(
      () => ensureFresh(providerId, opts),
      () => ensureFresh(providerId, opts),
    );
  }
  let tracked: Promise<string | null>;
  const task = (async (): Promise<string | null> => {
    const entry = readCredentialEntry(providerId);
    if (entry === null) return null;
    if (entry.type !== "oauth") return getCredential(providerId);
    const access = typeof entry.access === "string" ? entry.access : "";
    const refresh = typeof entry.refresh === "string" ? entry.refresh : "";
    if (opts.force !== true && !needsRefresh(entry.expires) && access !== "") return access;
    if (refresh === "") return access !== "" ? access : null;
    const server = typeof entry.server === "string" && entry.server !== "" ? entry.server : undefined;
    const grant = await refreshToken(refresh, {
      ...(server !== undefined ? { baseUrl: server } : {}),
      ...(opts.signal !== undefined ? { signal: opts.signal } : {}),
    });
    const expires = now() + grant.expiresIn * 1000;
    updateCredential(providerId, {
      access: grant.accessToken,
      refresh: grant.refreshToken,
      expires,
    });
    return grant.accessToken;
  })();
  tracked = task.finally(() => {
    if (refreshInFlight.get(inflightKey) === tracked) refreshInFlight.delete(inflightKey);
  });
  refreshInFlight.set(inflightKey, tracked);
  return tracked;
}
