// OpenCode 模型目录（Go / Zen）：公开 /v1/models 目录 → PickerModel 条目 + ModelRoute 表。
//
// 两个 provider：
//   - opencode-go（label "OpenCode Go"）：base = cfg.opencodeGoBase || https://opencode.ai/inference/go
//   - opencode（Zen）：base = cfg.opencodeZenBase || https://opencode.ai/zen
// 协议映射（每模型选一个我们支持的协议，优先序 messages → chat-completions → responses）：
//   messages         → wire anthropic-messages, baseUrl = api.messages.base_url
//   chat-completions → wire openai-completions, baseUrl = api["chat-completions"].base_url
//   responses        → wire openai-responses, baseUrl = api.responses.base_url
//   其它协议（generate-content / systemone / embeddings / images ...）→ skipped。
//
// 快照缓存：cfg.opencodeModelsCachePath → {"version":1,"fetchedAt","items","routes"}。
// 启动时同步读缓存构建 routes（不触网）；异步刷新后覆盖写回。缓存绝不含密钥材料。
// 远端目录（登录态 /api/config）尚未接入：刷新只拉两个公开端点，不发无用鉴权请求。
import { read, write } from "engine:granted";
import { fetch } from "engine:net";
import { createAbortController, emit } from "engine:runtime";
import type { AbortSignal } from "engine:runtime";
import type { PickerModel } from "../types.js";
import { loadRouterState, parseRoutes } from "../../router.js";
import type { ModelRoute } from "../../router.js";
import { isEffortLevel } from "../../effort.js";
import type { EffortLevel } from "../../effort.js";
import type { CacheRetention } from "../types.js";
import { getAuthSummary } from "./auth_store.js";
import { register as registerInflight } from "../inflight.js";

export type OpenCodeFlavor = "go" | "zen";

export const OPENCODE_GO_PROVIDER = "opencode-go";
export const OPENCODE_ZEN_PROVIDER = "opencode";
export const OPENCODE_GO_LABEL = "OpenCode Go";
export const OPENCODE_ZEN_LABEL = "OpenCode Zen";
export const DEFAULT_GO_BASE = "https://opencode.ai/inference/go";
export const DEFAULT_ZEN_BASE = "https://opencode.ai/zen";
export const CATALOG_CACHE_VERSION = 1;
export const OPENCODE_USER_AGENT = "thinkingjs/1.0";

export interface OpenCodeModelMeta {
  /** 选中的协议名（messages / chat-completions / responses）。 */
  protocol?: string;
  /** 支持协议清单（api map 的键；观测用）。 */
  apiProtocols?: string[];
  /** 输出上限（limit.output，含 quirk 修正）。 */
  maxTokens?: number;
  toolsSupported?: boolean;
  reasoningSupported?: boolean;
  /** 思考档位（能力面/参考目录修正；MVP 仅元数据，不宣称未列档位）。 */
  thinkingLevels?: string[];
  /** 长缓存保留不适用（请求层 cacheRetention=long 按 short 处理）。 */
  longCacheUnsupported?: boolean;
  /** Zen 免费模型（cost.text.input.price == 0；无凭证可用 Bearer public）。 */
  free?: boolean;
}

/** PickerModel 同形 + 可选 meta（quirk/能力标注）。 */
export interface OpenCodePickerModel extends PickerModel {
  meta?: OpenCodeModelMeta;
}

export interface CatalogSkip {
  provider: string;
  id: string;
  reason: string;
}

export interface CatalogBuildResult {
  items: OpenCodePickerModel[];
  routes: Record<string, ModelRoute>;
  skipped: CatalogSkip[];
}

export interface CatalogRefreshResult extends CatalogBuildResult {
  ok: boolean;
  error?: string;
  fetchedAt?: string;
}

/** 公开模型目录输入（fetchPublicModels 产物按 flavor 分组）。 */
export interface PublicModelsInput {
  go?: unknown[];
  zen?: unknown[];
}

/** 凭证状态（布尔；支持 flavor 键与 providerId 键两种写法，缺省 false）。 */
export interface CatalogCredentialState {
  go?: boolean;
  zen?: boolean;
  "opencode-go"?: boolean;
  opencode?: boolean;
}

/**
 * quirk 数据表（来源：实测/参考目录修正；MVP 请求字段不改，仅影响目录映射与 meta）。
 * - context/maxTokens 修正：参考目录与端点实测窗口差异。
 * - protocol 修正：Go 端点 qwen3.5-plus/3.6-plus 实际走 OpenAI 兼容 chat-completions。
 * - reasoning 抑制：kimi-k2.6 只收 Anthropic 式 thinking 对象（不下发 effort/字符串
 *   thinking）→ 强置 reasoning=false；grok-build-0.1（Zen）不支持显式 reasoningEffort。
 * - thinking 档位：Go 的 glm-5.2 / kimi-k2.6 只有 high/max（无 low/medium）。
 * - 长缓存保留不适用清单（请求层 long→short；含 minimax-m2.3，待目录复核）。
 * - Go qwen 系可开 enable_thinking（effort 开启时请求体顶层附加）。
 */
export const OPENCODE_MODEL_QUIRKS = {
  excludedModels: ["gpt-5.3-codex-spark"],
  contextOverrides: {
    "claude-sonnet-4": 200000,
    "claude-sonnet-4-5": 200000,
    "claude-opus-4-6": 1000000,
    "claude-sonnet-4-6": 1000000,
    "claude-opus-4.6": 1000000,
    "claude-sonnet-4.6": 1000000,
    "gpt-5.4": 272000,
  } as Readonly<Record<string, number>>,
  maxTokensOverrides: {
    "gpt-5.4": 128000,
  } as Readonly<Record<string, number>>,
  reasoningSuppressed: {
    any: ["kimi-k2.6"],
    go: [],
    zen: ["grok-build-0.1"],
  } as Readonly<{ any: readonly string[]; go: readonly string[]; zen: readonly string[] }>,
  protocolOverrides: {
    go: {
      "qwen3.5-plus": "chat-completions",
      "qwen3.6-plus": "chat-completions",
    },
  } as Readonly<Record<string, Readonly<Record<string, string>>>>,
  thinkingLevels: {
    go: {
      "glm-5.2": ["high", "max"],
      "kimi-k2.6": ["high", "max"],
    },
  } as Readonly<Record<string, Readonly<Record<string, readonly string[]>>>>,
  longCacheUnsupported: [
    "deepseek-v4-flash",
    "deepseek-v4-pro",
    "deepseek-v4.1-flash",
    "kimi-k2.5",
    "kimi-k2.6",
    "minimax-m2.7",
    "minimax-m2.3",
  ] as readonly string[],
  enableThinking: {
    go: ["qwen3.5-plus", "qwen3.6-plus"],
  } as Readonly<Record<string, readonly string[]>>,
} as const;

const LONG_CACHE_UNSUPPORTED: ReadonlySet<string> = new Set(
  OPENCODE_MODEL_QUIRKS.longCacheUnsupported,
);
const EXCLUDED_MODELS: ReadonlySet<string> = new Set(OPENCODE_MODEL_QUIRKS.excludedModels);

const REQUEST_EFFORT_ORDER: readonly string[] = ["minimal", "low", "medium", "high", "max"];

function flavorOfProvider(providerId: string | undefined): OpenCodeFlavor | null {
  if (providerId === OPENCODE_GO_PROVIDER) return "go";
  if (providerId === OPENCODE_ZEN_PROVIDER) return "zen";
  return null;
}

function clipEffortToAllowed(effort: EffortLevel, allowed: readonly string[]): EffortLevel {
  if (allowed.includes(effort)) return effort;
  const idx = REQUEST_EFFORT_ORDER.indexOf(effort);
  for (let i = Math.max(idx, 0) + 1; i < REQUEST_EFFORT_ORDER.length; i++) {
    const candidate = REQUEST_EFFORT_ORDER[i];
    if (allowed.includes(candidate) && isEffortLevel(candidate)) return candidate;
  }
  for (let i = REQUEST_EFFORT_ORDER.length - 1; i >= 0; i--) {
    const candidate = REQUEST_EFFORT_ORDER[i];
    if (allowed.includes(candidate) && isEffortLevel(candidate)) return candidate;
  }
  return effort;
}

export interface RequestQuirksOptions {
  /** cfg.reasoningEffort（原始字符串）。 */
  effort?: string;
  cacheRetention?: CacheRetention;
}

export interface RequestQuirksResult {
  /** 生效后的 effort（off/未设/被抑制 → undefined；档位裁剪后可能上抬）。 */
  effort?: EffortLevel;
  /** 请求体顶层是否附加 enable_thinking:true（Go qwen 系开启 effort 时）。 */
  enableThinking: boolean;
  /** 生效后的 cacheRetention（longCacheUnsupported 模型 long→short）。 */
  cacheRetention: CacheRetention;
}

/**
 * 请求层 quirk 收敛（catalog quirk 数据 → buildBody 请求参数）：
 * - reasoning 抑制模型（kimi-k2.6 / zen grok-build-0.1）不下发 thinking/reasoningEffort；
 * - thinking 档位仅 high/max 的模型（go glm-5.2 / kimi-k2.6）低档向上取 high；
 * - Go qwen3.5-plus/qwen3.6-plus 开启 effort 时顶层 enable_thinking:true；
 * - longCacheUnsupported 清单模型 cacheRetention=long 按 short 处理。
 */
export function requestQuirksFor(
  providerId: string | undefined,
  modelId: string,
  opts: RequestQuirksOptions = {},
): RequestQuirksResult {
  const cacheRetention = opts.cacheRetention ?? "short";
  let requested: EffortLevel | undefined;
  if (typeof opts.effort === "string") {
    const raw = opts.effort.trim();
    if (raw === "minimal") requested = "low";
    else if (isEffortLevel(raw) && raw !== "off") requested = raw;
  }
  const flavor = flavorOfProvider(providerId);
  if (flavor === null) {
    const plain: RequestQuirksResult = { enableThinking: false, cacheRetention };
    if (requested !== undefined) plain.effort = requested;
    return plain;
  }
  let effective = requested;
  if (effective !== undefined) {
    if (reasoningSuppressed(modelId, flavor)) {
      effective = undefined;
    } else {
      const allowed = OPENCODE_MODEL_QUIRKS.thinkingLevels[flavor]?.[modelId];
      if (allowed !== undefined && allowed.length > 0) {
        effective = clipEffortToAllowed(effective, allowed);
      }
    }
  }
  let enableThinking = false;
  if (effective !== undefined) {
    const list = OPENCODE_MODEL_QUIRKS.enableThinking[flavor];
    enableThinking = Array.isArray(list) && list.includes(modelId);
  }
  const effectiveRetention: CacheRetention =
    cacheRetention === "long" && LONG_CACHE_UNSUPPORTED.has(modelId) ? "short" : cacheRetention;
  const result: RequestQuirksResult = { enableThinking, cacheRetention: effectiveRetention };
  if (effective !== undefined) result.effort = effective;
  return result;
}

const DEFAULT_CONTEXT_WINDOW = 128000;
const DEFAULT_MAX_TOKENS = 16384;

const PROTOCOL_ORDER = ["messages", "chat-completions", "responses"] as const;
type SupportedProtocol = (typeof PROTOCOL_ORDER)[number];

function cfg(): Record<string, string | undefined> {
  return (globalThis as { __config?: Record<string, string | undefined> }).__config ?? {};
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function asString(value: unknown): string {
  return typeof value === "string" ? value : "";
}

function positiveNumber(value: unknown): number | undefined {
  return typeof value === "number" && Number.isFinite(value) && value > 0 ? value : undefined;
}

function unwrapText(text: string): string {
  return text.startsWith("\uFEFF") ? text.slice(1) : text;
}

function trimBase(base: string): string {
  return base.replace(/\/+$/, "");
}

export function flavorProviderId(flavor: OpenCodeFlavor): string {
  return flavor === "go" ? OPENCODE_GO_PROVIDER : OPENCODE_ZEN_PROVIDER;
}

export function opencodeBaseUrl(flavor: OpenCodeFlavor, override?: string): string {
  const c = cfg();
  const raw =
    override !== undefined
      ? override
      : flavor === "go"
        ? (c.opencodeGoBase ?? "")
        : (c.opencodeZenBase ?? "");
  const fallback = flavor === "go" ? DEFAULT_GO_BASE : DEFAULT_ZEN_BASE;
  return trimBase(raw.trim() !== "" ? raw.trim() : fallback);
}

function modelsUrl(flavor: OpenCodeFlavor, override?: string): string {
  const base = opencodeBaseUrl(flavor, override);
  return base.endsWith("/v1") ? base + "/models" : base + "/v1/models";
}

/** 拉取公开模型目录（GET {base}/v1/models；无需鉴权）。失败抛 Error（不含密钥）。 */
export async function fetchPublicModels(
  flavor: OpenCodeFlavor,
  opts: { baseUrl?: string; signal?: AbortSignal } = {},
): Promise<unknown[]> {
  const req: Parameters<typeof fetch>[0] = {
    url: modelsUrl(flavor, opts.baseUrl),
    method: "GET",
    headers: ["accept: application/json"],
  };
  if (opts.signal !== undefined) req.signal = opts.signal;
  const res = await fetch(req);
  if (res.status < 200 || res.status >= 300) {
    throw new Error("opencode models fetch failed: http_" + res.status);
  }
  let parsed: unknown;
  try {
    parsed = JSON.parse(res.body);
  } catch {
    throw new Error("opencode models response is not valid JSON");
  }
  const data = isRecord(parsed) ? parsed.data : undefined;
  if (!Array.isArray(data)) throw new Error("opencode models response missing data[]");
  return data;
}

function credentialFlag(state: unknown, providerId: string, flavor: OpenCodeFlavor): boolean {
  if (state === null || state === undefined) return false;
  if (typeof state === "boolean") return state;
  if (Array.isArray(state)) return state.includes(providerId) || state.includes(flavor);
  if (!isRecord(state)) return false;
  const keys = [providerId, flavor, flavor === "go" ? "go" : "zen"];
  for (const key of keys) {
    if (!(key in state)) continue;
    const value = state[key];
    if (typeof value === "boolean") return value;
    if (isRecord(value) && typeof value.authed === "boolean") return value.authed;
  }
  return false;
}

export function credentialStateFromAuth(): CatalogCredentialState {
  return {
    go: getAuthSummary(OPENCODE_GO_PROVIDER).authed,
    zen: getAuthSummary(OPENCODE_ZEN_PROVIDER).authed,
  };
}

function modelsForFlavor(input: unknown, flavor: OpenCodeFlavor): unknown[] {
  if (Array.isArray(input)) return flavor === "go" ? input : [];
  if (!isRecord(input)) return [];
  const candidate = input[flavor];
  if (Array.isArray(candidate)) return candidate;
  const providerKey = flavor === "go" ? OPENCODE_GO_PROVIDER : OPENCODE_ZEN_PROVIDER;
  const byProvider = input[providerKey];
  return Array.isArray(byProvider) ? byProvider : [];
}

function priceOf(raw: Record<string, unknown>): number | undefined {
  const cost = raw.cost;
  if (!isRecord(cost)) return undefined;
  const text = cost.text;
  if (!isRecord(text)) return undefined;
  const input = text.input;
  if (!isRecord(input)) return undefined;
  return typeof input.price === "number" && Number.isFinite(input.price)
    ? input.price
    : undefined;
}

function apiProtocolsOf(raw: Record<string, unknown>): string[] {
  const api = raw.api;
  if (!isRecord(api)) return [];
  return Object.keys(api);
}

function selectProtocol(
  api: Record<string, unknown>,
  flavor: OpenCodeFlavor,
  id: string,
): { protocol: SupportedProtocol; entry: Record<string, unknown> } | null {
  let selected: SupportedProtocol | null = null;
  let entry: Record<string, unknown> | null = null;
  for (const protocol of PROTOCOL_ORDER) {
    const candidate = api[protocol];
    if (isRecord(candidate)) {
      selected = protocol;
      entry = candidate;
      break;
    }
  }
  if (selected === null || entry === null) return null;
  // 协议修正（Go qwen 系实测走 chat-completions）：有 chat-completions 条目则换用它；
  // 否则在后续 baseUrl 处理中把 /anthropic 形态改判为 /openai/v1。
  const override = OPENCODE_MODEL_QUIRKS.protocolOverrides[flavor]?.[id];
  if (override !== undefined && override !== selected && override === "chat-completions") {
    const alt = api["chat-completions"];
    selected = "chat-completions";
    // 无 chat-completions 条目（或无 base_url）时保留原 entry（base_url 在 resolveBaseUrl
    // 里由 /anthropic 改判为 /openai/v1）；有可用条目则换用其 base_url。
    if (isRecord(alt) && asString(alt.base_url).trim() !== "") entry = alt;
  }
  return { protocol: selected, entry };
}

function convertAnthropicBaseToOpenAI(base: string): string {
  const trimmed = trimBase(base);
  if (trimmed.endsWith("/anthropic/v1")) return trimmed.slice(0, -"/anthropic/v1".length) + "/openai/v1";
  if (trimmed.endsWith("/anthropic")) return trimmed.slice(0, -"/anthropic".length) + "/openai/v1";
  if (trimmed.includes("/anthropic/")) return trimmed.replace("/anthropic/", "/openai/");
  return trimmed;
}

function wireForProtocol(protocol: SupportedProtocol): string {
  if (protocol === "messages") return "anthropic-messages";
  if (protocol === "chat-completions") return "openai-completions";
  return "openai-responses";
}

function resolveBaseUrl(
  api: Record<string, unknown>,
  protocol: SupportedProtocol,
  entry: Record<string, unknown>,
  flavor: OpenCodeFlavor,
  id: string,
  originallySelected: SupportedProtocol,
): string | undefined {
  let baseUrl = asString(entry.base_url).trim();
  const override = OPENCODE_MODEL_QUIRKS.protocolOverrides[flavor]?.[id];
  if (
    override === "chat-completions" &&
    originallySelected === "messages" &&
    protocol === "chat-completions"
  ) {
    const alt = api["chat-completions"];
    const altBase = isRecord(alt) ? asString(alt.base_url).trim() : "";
    if (altBase !== "") baseUrl = altBase;
    else if (baseUrl !== "") baseUrl = convertAnthropicBaseToOpenAI(baseUrl);
  }
  return baseUrl !== "" ? trimBase(baseUrl) : undefined;
}

function capabilitiesOf(raw: Record<string, unknown>): Record<string, unknown> {
  const caps = raw.capabilities;
  return isRecord(caps) ? caps : {};
}

function reasoningSuppressed(id: string, flavor: OpenCodeFlavor): boolean {
  const rules = OPENCODE_MODEL_QUIRKS.reasoningSuppressed;
  if (rules.any.includes(id)) return true;
  const flavorRules = rules[flavor];
  return Array.isArray(flavorRules) && flavorRules.includes(id);
}

function thinkingLevelsOf(
  id: string,
  flavor: OpenCodeFlavor,
  reasoningCap: Record<string, unknown>,
): string[] | undefined {
  const quirk = OPENCODE_MODEL_QUIRKS.thinkingLevels[flavor]?.[id];
  if (quirk !== undefined) return [...quirk];
  const effort = reasoningCap.effort;
  if (Array.isArray(effort)) {
    const levels = effort.filter((x): x is string => typeof x === "string" && x !== "");
    if (levels.length > 0) return levels;
  } else if (typeof effort === "string" && effort !== "") {
    return [effort];
  }
  return undefined;
}

function contextOverride(id: string): number | undefined {
  return OPENCODE_MODEL_QUIRKS.contextOverrides[id];
}

function maxTokensOverride(id: string): number | undefined {
  return OPENCODE_MODEL_QUIRKS.maxTokensOverrides[id];
}

interface BuildOneResult {
  item?: OpenCodePickerModel;
  route?: ModelRoute;
  routeKey?: string;
  skip?: CatalogSkip;
}

/** modalities.input：非空字符串数组才透传；其余（缺失 / 空数组 / 非字符串）不带该字段。 */
function modalitiesInputOf(modalities: unknown): string[] | undefined {
  if (!isRecord(modalities)) return undefined;
  const input = modalities.input;
  if (!Array.isArray(input)) return undefined;
  const out = input.filter((v): v is string => typeof v === "string" && v.trim() !== "");
  return out.length > 0 ? out : undefined;
}

function buildOne(
  flavor: OpenCodeFlavor,
  raw: unknown,
  credentialState: unknown,
): BuildOneResult {
  const provider = flavorProviderId(flavor);
  if (!isRecord(raw)) {
    return { skip: { provider, id: "", reason: "invalid_model" } };
  }
  const id = asString(raw.id).trim();
  if (id === "") return { skip: { provider, id: "", reason: "missing_id" } };
  if (EXCLUDED_MODELS.has(id)) return { skip: { provider, id, reason: "excluded_model" } };
  if (raw.type !== undefined && raw.type !== "chat") {
    return { skip: { provider, id, reason: "type_not_chat:" + String(raw.type) } };
  }

  // modalities.output 不含 text → 跳过（缺失 modalities 视为纯文本 chat）。
  const modalities = raw.modalities;
  if (isRecord(modalities)) {
    const output = modalities.output;
    if (output !== undefined) {
      if (!Array.isArray(output) || !output.includes("text")) {
        return { skip: { provider, id, reason: "modalities_output_no_text" } };
      }
    }
  }

  // modalities.input 透传给清单第二行（能力标签 text / image）；不带时消费侧视为纯文本。
  const input = modalitiesInputOf(modalities);

  const api = raw.api;
  if (!isRecord(api)) return { skip: { provider, id, reason: "no_api" } };
  const apiProtocols = apiProtocolsOf(raw);
  const selected = selectProtocol(api, flavor, id);
  if (selected === null) {
    return { skip: { provider, id, reason: "unsupported_protocol" } };
  }
  // 原始协议（不含 go qwen 修正）用于判断 baseUrl 是否需跟随改判。
  let originallySelected: SupportedProtocol = "messages";
  for (const protocol of PROTOCOL_ORDER) {
    if (isRecord(api[protocol])) {
      originallySelected = protocol;
      break;
    }
  }
  const baseUrl = resolveBaseUrl(
    api,
    selected.protocol,
    selected.entry,
    flavor,
    id,
    originallySelected,
  );
  if (baseUrl === undefined) return { skip: { provider, id, reason: "no_base_url" } };

  const limit = isRecord(raw.limit) ? raw.limit : {};
  const contextWindow =
    contextOverride(id) ?? positiveNumber(limit.context) ?? DEFAULT_CONTEXT_WINDOW;
  const maxTokens = maxTokensOverride(id) ?? positiveNumber(limit.output) ?? DEFAULT_MAX_TOKENS;

  const caps = capabilitiesOf(raw);
  const toolsCap = isRecord(caps.tools) ? caps.tools : {};
  const reasoningCap = isRecord(caps.reasoning) ? caps.reasoning : {};
  const toolsSupported = toolsCap.supported === true;
  const reasoningRaw = reasoningCap.supported === true;
  const reasoningSupported =
    reasoningRaw && !reasoningSuppressed(id, flavor) ? true : false;
  const thinkingLevels = thinkingLevelsOf(id, flavor, reasoningCap);
  const price = priceOf(raw);
  const free = price === 0;
  const longCacheUnsupported = LONG_CACHE_UNSUPPORTED.has(id);

  const name = asString(raw.name).trim() !== "" ? asString(raw.name).trim() : id;
  const authed = credentialFlag(credentialState, provider, flavor);

  const meta: OpenCodeModelMeta = {
    protocol: selected.protocol,
    apiProtocols,
    maxTokens,
    toolsSupported,
    reasoningSupported,
  };
  if (thinkingLevels !== undefined) meta.thinkingLevels = thinkingLevels;
  if (longCacheUnsupported) meta.longCacheUnsupported = true;
  if (free) meta.free = true;

  const item: OpenCodePickerModel = {
    provider,
    id,
    name,
    providerName: flavor === "go" ? OPENCODE_GO_LABEL : OPENCODE_ZEN_LABEL,
    contextWindow,
    reasoning: reasoningSupported,
    hasKey: authed,
    current: false,
    ...(input !== undefined ? { input } : {}),
    meta,
  };

  const route: ModelRoute = {
    model: id,
    baseUrl,
    wire: wireForProtocol(selected.protocol),
    auth: "bearer",
    credential: provider,
    sessionHeader: true,
    headers: ["user-agent: " + OPENCODE_USER_AGENT],
    contextWindow,
    maxTokens,
  };
  // Zen 免费模型无凭证也可用：Bearer public 作为 apiKey 兜底（auth_store 无凭证时
  // resolveRouteApiKey 走 route.apiKey；有凭证时仍优先现取凭证）。
  if (flavor === "zen" && free) route.apiKey = "public";

  return { item, route, routeKey: provider + "/" + id };
}

/**
 * 构建目录：公开模型列表 + 凭证状态 → {items, routes, skipped}。
 * （登录态远端目录未接入，不接收 remoteConfig 参数、不拉 /api/config。）
 */
export function buildCatalog(
  publicModels: unknown,
  credentialState: unknown,
): CatalogBuildResult {
  const items: OpenCodePickerModel[] = [];
  const routes: Record<string, ModelRoute> = {};
  const skipped: CatalogSkip[] = [];
  const flavors: OpenCodeFlavor[] = ["go", "zen"];
  for (const flavor of flavors) {
    const models = modelsForFlavor(publicModels, flavor);
    for (const raw of models) {
      const built = buildOne(flavor, raw, credentialState);
      if (built.skip !== undefined) skipped.push(built.skip);
      if (built.item !== undefined && built.route !== undefined && built.routeKey !== undefined) {
        items.push(built.item);
        routes[built.routeKey] = built.route;
      }
    }
  }
  return { items, routes, skipped };
}

// ---- 快照缓存 ----

export interface CatalogCache {
  version: 1;
  fetchedAt: string;
  items: OpenCodePickerModel[];
  routes: Record<string, ModelRoute>;
}

export function catalogCachePath(): string {
  const raw = cfg().opencodeModelsCachePath;
  return typeof raw === "string" ? raw.trim() : "";
}

function normalizeCachedItems(value: unknown): OpenCodePickerModel[] {
  if (!Array.isArray(value)) return [];
  const out: OpenCodePickerModel[] = [];
  for (const raw of value) {
    if (!isRecord(raw)) continue;
    const provider = asString(raw.provider);
    const id = asString(raw.id);
    const name = asString(raw.name);
    const contextWindow = positiveNumber(raw.contextWindow);
    if (provider === "" || id === "" || name === "" || contextWindow === undefined) continue;
    const item: OpenCodePickerModel = {
      provider,
      id,
      name,
      contextWindow,
      reasoning: raw.reasoning === true,
      hasKey: raw.hasKey === true,
      current: raw.current === true,
    };
    if (typeof raw.providerName === "string" && raw.providerName !== "") {
      item.providerName = raw.providerName;
    } else if (provider === OPENCODE_GO_PROVIDER) {
      item.providerName = OPENCODE_GO_LABEL;
    } else if (provider === OPENCODE_ZEN_PROVIDER) {
      item.providerName = OPENCODE_ZEN_LABEL;
    }
    if (isRecord(raw.meta)) item.meta = { ...(raw.meta as OpenCodeModelMeta) };
    const cachedInput = Array.isArray(raw.input) ? raw.input.filter((v): v is string => typeof v === "string") : [];
    if (cachedInput.length > 0) item.input = cachedInput;
    out.push(item);
  }
  return out;
}

/** 同步读目录缓存（文件缺失/损坏/版本不符 → null；routes 经 router 归一）。 */
export function loadCatalogCache(): CatalogCache | null {
  const path = catalogCachePath();
  if (path === "") return null;
  let text: string;
  try {
    text = unwrapText(read(path));
  } catch {
    return null;
  }
  const trimmed = text.trim();
  if (trimmed === "") return null;
  let parsed: unknown;
  try {
    parsed = JSON.parse(trimmed);
  } catch {
    return null;
  }
  if (!isRecord(parsed) || parsed.version !== CATALOG_CACHE_VERSION) return null;
  if (!Array.isArray(parsed.items) || !isRecord(parsed.routes)) return null;
  const routes = parseRoutes(JSON.stringify(parsed.routes));
  const fetchedAtRaw = parsed.fetchedAt;
  const fetchedAt =
    typeof fetchedAtRaw === "string"
      ? fetchedAtRaw
      : typeof fetchedAtRaw === "number" && Number.isFinite(fetchedAtRaw)
        ? new Date(fetchedAtRaw).toISOString()
        : "";
  return {
    version: 1,
    fetchedAt,
    items: normalizeCachedItems(parsed.items),
    routes,
  };
}

/** 覆盖写目录缓存（空路径/写失败 → false；不抛）。 */
export function writeCatalogCache(catalog: CatalogBuildResult, fetchedAt: string): boolean {
  const path = catalogCachePath();
  if (path === "") return false;
  const cache: CatalogCache = {
    version: 1,
    fetchedAt,
    items: catalog.items,
    routes: catalog.routes,
  };
  try {
    write(path, JSON.stringify(cache, null, 2) + "\n");
    return true;
  } catch {
    return false;
  }
}

// ---- 进程内当前目录状态 + 订阅（供 agent router 合并）----

let currentCatalog: CatalogBuildResult | null = null;
let currentFetchedAt = "";
let refreshInFlight: Promise<CatalogRefreshResult> | null = null;
const catalogListeners: Array<(catalog: CatalogBuildResult) => void> = [];

/** 订阅目录更新（同步合并 routes 用）；返回取消订阅函数。 */
export function subscribeCatalog(listener: (catalog: CatalogBuildResult) => void): () => void {
  catalogListeners.push(listener);
  return () => {
    const index = catalogListeners.indexOf(listener);
    if (index >= 0) catalogListeners.splice(index, 1);
  };
}

function notifyCatalog(catalog: CatalogBuildResult): void {
  for (const listener of [...catalogListeners]) {
    try {
      listener(catalog);
    } catch {
      // 订阅者异常不阻断其它订阅者/刷新流程
    }
  }
}

function applyCredentialFlags(catalog: CatalogBuildResult): CatalogBuildResult {
  const state = credentialStateFromAuth();
  const items = catalog.items.map((item) => {
    const flavor: OpenCodeFlavor = item.provider === OPENCODE_ZEN_PROVIDER ? "zen" : "go";
    return {
      ...item,
      hasKey: credentialFlag(state, item.provider, flavor),
    };
  });
  return { items, routes: catalog.routes, skipped: catalog.skipped };
}

/**
 * 同步读缓存并更新进程内状态（启动/恢复/set_model 校验用；不触网、不通知订阅）。
 * 缓存缺失时保留当前内存目录（若有）。
 */
export function syncCatalogFromCache(): CatalogBuildResult | null {
  const cached = loadCatalogCache();
  if (cached !== null) {
    // 磁盘缓存比内存旧（例如写缓存失败）时保留内存新目录，避免倒退。
    if (currentCatalog === null || currentFetchedAt === "" || cached.fetchedAt >= currentFetchedAt) {
      currentCatalog = {
        items: cached.items,
        routes: cached.routes,
        skipped: [],
      };
      currentFetchedAt = cached.fetchedAt;
    }
  }
  return currentCatalog;
}

/** 当前（内存优先，回落磁盘缓存的）目录路由表同步读取。 */
export function loadThinkingRoutesSync(): Record<string, ModelRoute> {
  const catalog = syncCatalogFromCache();
  return catalog !== null ? catalog.routes : {};
}

/** 用缓存 + 当前凭证状态构建目录快照（get_models 初始 emit 用；无缓存 → null）。 */
export function buildCatalogFromCache(): CatalogBuildResult | null {
  const cached = syncCatalogFromCache();
  if (cached === null) return null;
  return applyCredentialFlags(cached);
}

function fetchPublicModelsSafe(
  flavor: OpenCodeFlavor,
  signal?: AbortSignal,
): Promise<{ ok: true; models: unknown[] } | { ok: false; error: string }> {
  return fetchPublicModels(flavor, signal !== undefined ? { signal } : {}).then(
    (models) => ({ ok: true as const, models }),
    (e: unknown) => ({
      ok: false as const,
      error: e instanceof Error ? e.message : String(e),
    }),
  );
}

/**
 * 单 flavor 失败时的目录合并：成功 flavor 用 fresh 结果；失败 flavor 保留 previous
 * 上一次的 items/routes（不置空）；凭证 hasKey 按当前凭证状态刷新。
 */
export function mergePartialCatalog(
  fresh: CatalogBuildResult,
  previous: CatalogBuildResult | null,
  ok: { go: boolean; zen: boolean },
): CatalogBuildResult {
  const items: OpenCodePickerModel[] = [];
  const routes: Record<string, ModelRoute> = {};
  const skipped: CatalogSkip[] = [...fresh.skipped];
  const flavors: OpenCodeFlavor[] = ["go", "zen"];
  const belongs = (key: string, route: ModelRoute, providerId: string): boolean =>
    key.startsWith(providerId + "/") || route.credential === providerId;
  for (const flavor of flavors) {
    const providerId = flavorProviderId(flavor);
    const source = ok[flavor] ? fresh : previous;
    if (source === null) continue;
    for (const item of source.items) {
      if (item.provider === providerId) items.push(item);
    }
    for (const [key, route] of Object.entries(source.routes)) {
      if (belongs(key, route, providerId)) routes[key] = route;
    }
    if (!ok[flavor] && previous !== null) {
      for (const skip of previous.skipped) {
        if (skip.provider === providerId) skipped.push(skip);
      }
    }
  }
  return applyCredentialFlags({ items, routes, skipped });
}

/**
 * 异步刷新目录：拉两个公开端点 → 构建（合并部分失败保留的旧 flavor）→ 覆盖写缓存
 * → 通知订阅者 → 返回结果。并发调用共享同一在途刷新。两端都失败 → ok:false（保留
 * 上次目录，不写缓存）。远端目录未接入：不拉 /api/config。
 */
export function refreshCatalog(opts: { signal?: AbortSignal } = {}): Promise<CatalogRefreshResult> {
  if (refreshInFlight !== null) return refreshInFlight;
  const controller = createAbortController();
  const external = opts.signal;
  if (external !== undefined) {
    if (external.aborted) controller.abort();
    else external.addEventListener("abort", () => controller.abort());
  }
  const signal = controller.signal;
  const task = (async (): Promise<CatalogRefreshResult> => {
    const [go, zen] = await Promise.all([
      fetchPublicModelsSafe("go", signal),
      fetchPublicModelsSafe("zen", signal),
    ]);
    const cachedPrevious = loadCatalogCache();
    const previous: CatalogBuildResult | null =
      currentCatalog ??
      (cachedPrevious !== null
        ? { items: cachedPrevious.items, routes: cachedPrevious.routes, skipped: [] }
        : null);
    if (!go.ok && !zen.ok) {
      return {
        ok: false,
        error: "models_fetch_failed",
        items: previous !== null ? previous.items : [],
        routes: previous !== null ? previous.routes : {},
        skipped: previous !== null ? previous.skipped : [],
      };
    }
    const fresh = buildCatalog(
      { go: go.ok ? go.models : [], zen: zen.ok ? zen.models : [] },
      credentialStateFromAuth(),
    );
    const merged = mergePartialCatalog(fresh, previous, { go: go.ok, zen: zen.ok });
    const fetchedAt = new Date().toISOString();
    writeCatalogCache(merged, fetchedAt);
    currentCatalog = merged;
    currentFetchedAt = fetchedAt;
    const result: CatalogRefreshResult = { ok: true, ...merged, fetchedAt };
    notifyCatalog(merged);
    return result;
  })();
  const tracked = registerInflight(task, () => controller.abort());
  const resultPromise = tracked.then(
    (value) => {
      refreshInFlight = null;
      return value;
    },
    (err) => {
      refreshInFlight = null;
      throw err;
    },
  );
  refreshInFlight = resultPromise;
  return resultPromise;
}

export interface CatalogRefreshEmitOptions {
  signal?: AbortSignal;
}

/** 登录成功/命令触发的目录刷新 + models 事件（source:"thinking"；带当前 selected 标记）。 */
export async function refreshCatalogAndEmitModels(
  opts: CatalogRefreshEmitOptions = {},
): Promise<CatalogRefreshResult> {
  const result = await refreshCatalog(opts);
  if (opts.signal !== undefined && opts.signal.aborted) return result;
  emitThinkingModels(result);
  return result;
}

/** 当前选中模型键：router-state（latest）优先，其次 cfg.model（pi 引导/CLI 缺省）。 */
export function currentSelectedModelKey(): string {
  const c = cfg();
  const spath = c.sessionPath;
  if (typeof spath === "string" && spath !== "") {
    const state = loadRouterState(spath);
    if (state !== null && state.model !== null && state.model !== "") return state.model;
  }
  return typeof c.model === "string" ? c.model : "";
}

/** 按当前选中路由键标记 PickerModel.current（返回新对象数组，不改缓存对象）。 */
export function markCurrentModels<T extends { provider: string; id: string; current: boolean }>(
  items: readonly T[],
  selected: string,
): T[] {
  return items.map((item) => ({
    ...item,
    current: selected !== "" && item.provider + "/" + item.id === selected,
  }));
}

/** 把目录刷新结果按当前选中模型标记后 emit("models", {source:"thinking", ...})。 */
export function emitThinkingModels(result: CatalogRefreshResult): void {
  const items = markCurrentModels(result.items, currentSelectedModelKey());
  if (result.ok) {
    emit("models", { source: "thinking", ok: true, items });
  } else {
    emit("models", {
      source: "thinking",
      ok: false,
      items,
      error: result.error ?? "refresh_failed",
    });
  }
}

/** 当前目录 fetchedAt（观测/缓存测试用；未刷新时代空串）。 */
export function catalogFetchedAt(): string {
  return currentFetchedAt;
}