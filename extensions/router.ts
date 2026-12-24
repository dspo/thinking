// Provider 路由 + 模型降级（业务层，M15-c；architecture.md §19.2 M15 / §20.3）。
//
// 职责边界：
//   - 虚拟模型解析：routes 把业务侧模型名（cfg.model / fallback 列表项）映射到物理
//     route（model + 可选 baseUrl/wire/apiKey）；未命中 → identity route（{model: 名称}）。
//   - 降级顺序：fallbacks 为有序模型名列表；nextFallback 跳过当前模型与已尝试项，
//     每个模型每轮降级序列最多尝试一次（有界，无环）。
//   - 路由态持久化：active 模型 + 已尝试集序列化为 RouterState，经 session custom entry
//     （customType "router-state"）append-only 落盘；load 缺失/损坏/坏数据 → fresh。
//
// 缓存不变量（§20.3）：
//   - 同一模型的 retry 由 agent.streamTurn 重发逐字节一致的请求体（M11），本模块不介入。
//   - 切换模型是 **sanctioned 缓存重置**：不同模型是不同缓存键，agent 在切换时 emit
//     `model_fallback` 并以新物理 model 重建请求；绝不尝试复用/改写旧模型已缓存前缀。
//
// 纯函数 + 一个轻度有状态 router（无引擎依赖；可被任意业务/扩展复用）。
/** 物理 route：虚拟模型名最终落到哪里。缺省字段继承 agent 的全局 cfg。 */
export interface ModelRoute {
  /** wire 上真正下发的模型 id。 */
  model: string;
  /** endpoint 根（如 https://api.anthropic.com；含 /v1 亦可）。缺省继承 cfg.baseUrl。 */
  baseUrl?: string;
  /** wire 方言（预留；MVP 仅 anthropic-messages，其它值由调用方拒绝）。 */
  wire?: string;
  /** 该 route 的鉴权 key。缺省继承 cfg.apiKey。 */
  apiKey?: string;
  /** anthropic wire 的鉴权头风格：缺省 api-key（x-api-key）；bearer 用 Authorization Bearer。 */
  auth?: "api-key" | "bearer";
  /** 凭证引用（providerId）：请求时经 auth_store 现取 key；缺省用 route.apiKey。 */
  credential?: string;
  /** 追加 x-opencode-session 会话稳定头（由 sessionPath sha256 派生）。 */
  sessionHeader?: boolean;
  /** 附加静态请求头行（libcurl 形状 "K: V"）。 */
  headers?: string[];
  /** 模型上下文窗口（供上下文占用事件/压缩阈值参考）。 */
  contextWindow?: number;
  /** 模型单次输出 token 上限（目录 limit.output；generation 请求 max_tokens 使用）。 */
  maxTokens?: number;
}

/** 路由配置：虚拟模型表 + 有序降级链。 */
export interface RouterConfig {
  /** 虚拟模型名 → 物理 route。 */
  routes?: Record<string, ModelRoute>;
  /** 当前模型失败时依次尝试的模型名（虚拟名或物理名）。 */
  fallbacks?: string[];
}

/** 可序列化路由态（custom entry data 原样承载，JSON round-trip 稳定）。 */
export interface RouterState {
  /** 当前选中模型名（虚拟名或物理名；null = 尚未选择）。 */
  model: string | null;
  /** 本次降级序列已尝试的模型名（去重、保序；写入时点快照）。 */
  tried: string[];
}

/** 路由态存取口（新内核下由会话文档承载；宿主/运行时注入）。 */
export interface RouterStateSource {
  load(sessionPath: string): unknown;
  save(sessionPath: string, state: RouterState): void;
}

let stateSource: RouterStateSource | null = null;

/** 注入/清除路由态来源（null = 无来源，load 恒 null、save no-op）。 */
export function setRouterStateSource(source: RouterStateSource | null): void {
  stateSource = source;
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

// 原型污染键：JSON 配置对象里出现时跳过（不写入路由表）。
const UNSAFE_KEYS: ReadonlySet<string> = new Set(["__proto__", "constructor", "prototype"]);

// 字符串数组归一：去空白、丢空项、去重（保序）。
function uniqueNames(values: readonly unknown[]): string[] {
  const out: string[] = [];
  const seen = new Set<string>();
  for (const value of values) {
    if (typeof value !== "string") continue;
    const name = value.trim();
    if (name === "" || seen.has(name)) continue;
    seen.add(name);
    out.push(name);
  }
  return out;
}

// 单条 route 校验/归一：model 必填非空；可选字符串字段空值视为缺省；
// 新扩展字段（auth/credential/sessionHeader/headers/contextWindow）严格类型校验，
// 非法值丢弃（绝不把坏配置透传给 wire/请求头构造）。
export function normalizeRoute(value: unknown): ModelRoute | null {
  if (!isRecord(value)) return null;
  const model = value.model;
  if (typeof model !== "string" || model === "") return null;
  const route: ModelRoute = { model };
  for (const key of ["baseUrl", "wire", "apiKey", "credential"] as const) {
    const field = value[key];
    if (typeof field === "string" && field !== "") route[key] = field;
  }
  if (value.auth === "api-key" || value.auth === "bearer") route.auth = value.auth;
  if (typeof value.sessionHeader === "boolean") route.sessionHeader = value.sessionHeader;
  if (Array.isArray(value.headers)) {
    const headers = value.headers.filter(
      (h): h is string => typeof h === "string" && h.trim() !== "",
    );
    if (headers.length > 0) route.headers = headers;
  }
  if (
    typeof value.contextWindow === "number" &&
    Number.isFinite(value.contextWindow) &&
    value.contextWindow > 0
  ) {
    route.contextWindow = value.contextWindow;
  }
  if (
    typeof value.maxTokens === "number" &&
    Number.isFinite(value.maxTokens) &&
    value.maxTokens > 0
  ) {
    route.maxTokens = Math.floor(value.maxTokens);
  }
  return route;
}

// route 副本（headers 数组深拷贝，内部表不可被外部/调用方通过别名改写）。
function copyRoute(route: ModelRoute): ModelRoute {
  const copy: ModelRoute = { ...route };
  if (route.headers !== undefined) copy.headers = [...route.headers];
  return copy;
}

// RouterState 校验（持久化读路径容错）：model 非字符串且非 null → 整体无效；
// tried 非数组按空集处理。缺字段（{}）等价 fresh。
function normalizeRouterState(value: unknown): RouterState | null {
  if (!isRecord(value)) return null;
  const rawModel = value.model;
  if (rawModel !== undefined && rawModel !== null && typeof rawModel !== "string") return null;
  const model = typeof rawModel === "string" && rawModel !== "" ? rawModel : null;
  const tried = Array.isArray(value.tried) ? uniqueNames(value.tried) : [];
  return { model, tried };
}

/**
 * 解析 cfg.virtualModels（RouterConfig.routes JSON 文本）。
 * 配置面容错：空/非法 JSON/非对象 → {}（identity 路由）；坏条目逐项跳过。
 */
export function parseRoutes(raw: string | undefined): Record<string, ModelRoute> {
  const text = (raw ?? "").trim();
  if (text === "") return {};
  let parsed: unknown;
  try {
    parsed = JSON.parse(text);
  } catch {
    return {};
  }
  if (!isRecord(parsed)) return {};
  const routes: Record<string, ModelRoute> = {};
  for (const [name, value] of Object.entries(parsed)) {
    if (name === "" || UNSAFE_KEYS.has(name)) continue;
    const route = normalizeRoute(value);
    if (route !== null) routes[name] = route;
  }
  return routes;
}

/**
 * 解析 cfg.fallbackModels：JSON 数组文本或逗号分隔列表；非法/空 → []（无降级）。
 * 与 cfg.plugins 同口径：以 "[" 开头但解析失败时回落逗号分隔（配置面容错）。
 */
export function parseFallbackModels(raw: string | undefined): string[] {
  const text = (raw ?? "").trim();
  if (text === "") return [];
  if (text.startsWith("[")) {
    try {
      const parsed: unknown = JSON.parse(text);
      if (Array.isArray(parsed)) return uniqueNames(parsed);
    } catch {
      // 非 JSON：按逗号分隔列表处理
    }
  }
  return uniqueNames(text.split(","));
}

/**
 * Provider 路由器：虚拟模型解析 + 有界降级顺序 + 可持久化状态。
 *
 * 并发/生命周期：每次 agent run 一个实例（进程内），无共享可变全局；切换模型只在
 * agent loop 的请求边界发生（不在流/工具执行中）。
 */
export class ProviderRouter {
  private readonly routes = new Map<string, ModelRoute>();
  private readonly fallbacks: string[];
  private active: string | null = null;
  private tried: string[] = [];

  constructor(config: RouterConfig = {}) {
    for (const [name, value] of Object.entries(config.routes ?? {})) {
      if (name === "" || UNSAFE_KEYS.has(name)) continue;
      const route = normalizeRoute(value);
      if (route !== null) this.routes.set(name, route);
    }
    this.fallbacks = uniqueNames(config.fallbacks ?? []);
  }

  /** 虚拟名 → 物理 route；未命中返回 identity（{model: 名称}）。返回副本，内部表不可改。 */
  resolve(modelName: string): ModelRoute {
    const route = this.routes.get(modelName);
    return route !== undefined ? copyRoute(route) : { model: modelName };
  }

  /**
   * 合并路由表（新增/覆盖条目；供 thinking 目录异步到达后并入）。
   * 坏条目/原型污染键跳过；返回实际并入的条目数。
   */
  mergeRoutes(routes: Record<string, ModelRoute>): number {
    let merged = 0;
    for (const [name, value] of Object.entries(routes)) {
      if (name === "" || UNSAFE_KEYS.has(name)) continue;
      const route = normalizeRoute(value);
      if (route === null) continue;
      this.routes.set(name, route);
      merged++;
    }
    return merged;
  }

  /**
   * 下一个降级模型：按 fallbacks 顺序取第一个既非当前模型、也未被尝试过的项。
   * 无可用项 → null（链耗尽；调用方必须停止，保证有界无环）。
   */
  nextFallback(currentModel: string, alreadyTried: readonly string[]): string | null {
    const tried = new Set(alreadyTried);
    tried.add(currentModel); // 降级链不回头：当前模型同样视为已尝试
    for (const candidate of this.fallbacks) {
      if (!tried.has(candidate)) return candidate;
    }
    return null;
  }

  /** 当前选中模型名；null = 尚未选择。 */
  get activeModel(): string | null {
    return this.active;
  }

  /** 本次降级序列已尝试模型（副本）。 */
  triedModels(): readonly string[] {
    return [...this.tried];
  }

  /** 选中模型（记录到 state；幂等）。 */
  setActive(modelName: string): void {
    this.active = modelName;
  }

  /** 记录一个已尝试模型（去重保序）。 */
  markTried(modelName: string): void {
    if (!this.tried.includes(modelName)) this.tried.push(modelName);
  }

  /** 开始新的降级序列（新 run）：清空 tried，保留 active。 */
  resetTried(): void {
    this.tried = [];
  }

  /** 可序列化路由态（custom entry data 原样承载）。 */
  state(): RouterState {
    return { model: this.active, tried: [...this.tried] };
  }

  /** 恢复路由态；缺失/非法（null）→ fresh（active=null、tried=[]）。 */
  restore(state: unknown): void {
    const parsed = normalizeRouterState(state);
    if (parsed === null) {
      this.active = null;
      this.tried = [];
      return;
    }
    this.active = parsed.model;
    this.tried = parsed.tried;
  }
}

/**
 * 读取当前路由态（来自注入的 RouterStateSource）。
 * 缺失/损坏/坏数据 → null（fresh），绝不阻断 agent 启动。
 */
export function loadRouterState(sessionPath: string): RouterState | null {
  try {
    if (stateSource === null) return null;
    return normalizeRouterState(stateSource.load(sessionPath));
  } catch {
    return null;
  }
}

/** 写入路由态（经注入的 RouterStateSource；无来源时 no-op）。 */
export function saveRouterState(sessionPath: string, state: RouterState): void {
  if (stateSource === null) return;
  stateSource.save(sessionPath, { model: state.model, tried: [...state.tried] });
}
