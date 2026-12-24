// 模型目录条目与选择逻辑（TUI 模型面板与 /model 参数解析共用；纯函数不依赖 Ink）。
export interface ModelItem {
  provider: string;
  id: string;
  name: string;
  routeKey: string;
  providerName: string;
  contextWindow?: number;
  reasoning: boolean;
  hasKey: boolean;
  free: boolean;
  current: boolean;
  input?: string[];
  meta?: Record<string, unknown>;
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

/** 规范化 event:models 条目（容忍旧测试/部分字段缺失；缺 id 丢弃）。 */
export function asModels(value: unknown): ModelItem[] {
  if (!Array.isArray(value)) return [];
  const out: ModelItem[] = [];
  for (const raw of value) {
    if (!isRecord(raw)) continue;
    const id = typeof raw.id === "string" ? raw.id : "";
    if (id === "") continue;
    const provider = typeof raw.provider === "string" ? raw.provider : "";
    const name = typeof raw.name === "string" && raw.name !== "" ? raw.name : id;
    const providerName =
      typeof raw.providerName === "string" && raw.providerName !== ""
        ? raw.providerName
        : provider;
    const meta = isRecord(raw.meta) ? { ...raw.meta } : undefined;
    const item: ModelItem = {
      provider,
      id,
      name,
      routeKey: provider !== "" ? `${provider}/${id}` : id,
      providerName,
      reasoning: raw.reasoning === true,
      hasKey: raw.hasKey === true,
      free: meta?.free === true,
      current: raw.current === true,
    };
    if (typeof raw.contextWindow === "number" && Number.isFinite(raw.contextWindow)) {
      item.contextWindow = raw.contextWindow;
    }
    if (Array.isArray(raw.input)) {
      const input = raw.input.filter(
        (entry): entry is string => typeof entry === "string" && entry !== "",
      );
      if (input.length > 0) item.input = input;
    }
    if (meta !== undefined) item.meta = meta;
    out.push(item);
  }
  return out;
}

/** 上下文窗口短标签（1M / 500k / 128k）。 */
export function modelContextShort(contextWindow?: number): string {
  if (contextWindow === undefined || contextWindow <= 0) return "";
  if (contextWindow >= 1_000_000) {
    const millions = Math.round(contextWindow / 100_000) / 10;
    return `${millions}M`;
  }
  if (contextWindow >= 1000) return `${Math.round(contextWindow / 1000)}k`;
  return String(contextWindow);
}

/** 按空白分词 AND 匹配路由键/provider/展示名/id（大小写不敏感）。 */
export function filterModels(models: readonly ModelItem[], query: string): ModelItem[] {
  const tokens = query
    .trim()
    .toLowerCase()
    .split(/\s+/)
    .filter((token) => token !== "");
  if (tokens.length === 0) return [...models];
  return models.filter((model) => {
    const haystack = [
      model.routeKey,
      model.provider,
      model.providerName,
      model.id,
      model.name,
    ]
      .join(" ")
      .toLowerCase();
    return tokens.every((token) => haystack.includes(token));
  });
}

export type ModelArgChoice =
  | { kind: "picker"; filter: string }
  | { kind: "select"; routeKey: string; provider: string }
  | { kind: "raw"; value: string };

/**
 * /model 参数解析：
 * - 空参数 → 打开模型面板；
 * - 精确 routeKey（opencode-go/glm-5.2）或唯一 id/name → 直接切换；
 * - 多个匹配 → 打开面板并预填筛选；
 * - 无匹配 → 保留旧行为（直接 setModel 原始值，兼容自定义模型）。
 */
export function resolveModelArg(models: readonly ModelItem[], rawArg: string): ModelArgChoice {
  const arg = rawArg.trim();
  if (arg === "") return { kind: "picker", filter: "" };
  const exactRoute = models.find((model) => model.routeKey === arg);
  if (exactRoute !== undefined) {
    return { kind: "select", routeKey: exactRoute.routeKey, provider: exactRoute.provider };
  }
  const lower = arg.toLowerCase();
  const exact = models.filter(
    (model) => model.id.toLowerCase() === lower || model.name.toLowerCase() === lower,
  );
  if (exact.length === 1) {
    const hit = exact[0]!;
    return { kind: "select", routeKey: hit.routeKey, provider: hit.provider };
  }
  if (models.length > 0 && filterModels(models, arg).length > 0) {
    return { kind: "picker", filter: arg };
  }
  return { kind: "raw", value: arg };
}

/** 路由键所属 provider（优先目录条目；否则取 "/" 前缀）。 */
export function providerForRoute(models: readonly ModelItem[], routeKey: string): string {
  const hit = models.find((model) => model.routeKey === routeKey);
  if (hit !== undefined) return hit.provider;
  const slash = routeKey.indexOf("/");
  return slash > 0 ? routeKey.slice(0, slash) : "";
}
