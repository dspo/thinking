// TUI 事件归约与视图状态（纯函数，测试可直接驱动合成事件流）。
import type { HostEvent, SubmitResponse } from "./ffi.ts";
import {
  applyLoginEvent,
  emptyState as emptyLoginState,
  type LoginBackendEvent,
  type LoginViewState,
} from "../../extensions/providers/opencode/login_ui.ts";
import { asModels, type ModelItem } from "./models.ts";

export interface ViewEntry {
  id: string;
  kind: string;
  body: Record<string, unknown>;
  parentId: string | null;
  seq: number;
}

export interface SessionSummary {
  sessionId: string;
  title: string;
  cwd: string;
  model: string;
  updatedAt: number;
  archived?: boolean;
}

export interface TaskSummary {
  id: string;
  name: string;
  status: string;
  phase?: string;
  owner?: string | null;
  waitingOn?: string[];
  [key: string]: unknown;
}

export interface WakeState {
  active: boolean;
  at: number | null;
}

export interface LivePartial {
  runId: string;
  seq: number;
  targets: Record<string, string>;
}

export interface InboxItem {
  id: string;
  kind: string;
  content: string;
  state: string;
  seq: number;
}

export interface SubagentTab {
  sessionId: string;
  viewId: string | null;
  cursor: number;
  entries: ViewEntry[];
  before: string | null;
  docs: Record<string, unknown>;
  tasks: TaskSummary[];
  wake: WakeState;
  livePartial: LivePartial[];
}

export type TuiPane = "transcript" | "inspect";

export interface TuiState {
  screen: "sessions" | "transcript";
  sessions: SessionSummary[];
  sessionIndex: number;
  activeSessionId: string | null;
  readOnly: boolean;
  viewId: string | null;
  cursor: number;
  entries: ViewEntry[];
  before: string | null;
  docs: Record<string, unknown>;
  tasks: TaskSummary[];
  wake: WakeState;
  livePartial: LivePartial[];
  lastError: string | null;
  events: HostEvent[];
  pane: TuiPane;
  login: LoginViewState;
  models: ModelItem[];
  modelsLoaded: boolean;
  modelsPending: boolean;
  modelsOk: boolean;
  modelsError: string;
  lastUsage: unknown | null;
  subagent: SubagentTab | null;
}

export function createInitialState(): TuiState {
  return {
    screen: "sessions",
    sessions: [],
    sessionIndex: 0,
    activeSessionId: null,
    readOnly: false,
    viewId: null,
    cursor: 0,
    entries: [],
    before: null,
    docs: {},
    tasks: [],
    wake: { active: false, at: null },
    livePartial: [],
    lastError: null,
    events: [],
    pane: "transcript",
    login: emptyLoginState(),
    models: [],
    modelsLoaded: false,
    modelsPending: false,
    modelsOk: false,
    modelsError: "",
    lastUsage: null,
    subagent: null,
  };
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function asEntries(value: unknown): ViewEntry[] {
  if (!Array.isArray(value)) return [];
  return value.filter(isRecord).map((raw) => ({
    id: String(raw.id ?? ""),
    kind: String(raw.kind ?? ""),
    body: isRecord(raw.body) ? raw.body : {},
    parentId: typeof raw.parentId === "string" ? raw.parentId : null,
    seq: typeof raw.seq === "number" ? raw.seq : 0,
  }));
}

function asTasks(value: unknown): TaskSummary[] {
  if (!Array.isArray(value)) return [];
  return value.filter(isRecord).map((raw) => ({
    ...raw,
    id: String(raw.id ?? ""),
    name: String(raw.name ?? ""),
    status: String(raw.status ?? "pending"),
  }));
}

function asWake(value: unknown): WakeState | null {
  if (!isRecord(value)) return null;
  return {
    active: value.active === true,
    at: typeof value.at === "number" ? value.at : null,
  };
}

function mergeTasks(existing: TaskSummary[], incoming: TaskSummary[]): TaskSummary[] {
  if (incoming.length === 0) return existing;
  const next = existing.map((task) => ({ ...task }));
  for (const task of incoming) {
    const index = next.findIndex((item) => item.id === task.id);
    if (index >= 0) next[index] = { ...next[index], ...task };
    else next.push({ ...task });
  }
  return next;
}

function parseDocs(value: unknown): Record<string, unknown> {
  return isRecord(value) ? { ...value } : {};
}

function applyCommitToCollections(
  state: {
    cursor: number;
    entries: ViewEntry[];
    before: string | null;
    docs: Record<string, unknown>;
    tasks: TaskSummary[];
    livePartial: LivePartial[];
  },
  event: HostEvent,
): {
  cursor: number;
  entries: ViewEntry[];
  before: string | null;
  docs: Record<string, unknown>;
  tasks: TaskSummary[];
  livePartial: LivePartial[];
} {
  const dropped = new Set(
    Array.isArray(event.dropped)
      ? event.dropped.filter((id): id is string => typeof id === "string")
      : [],
  );
  const entries = state.entries.filter((entry) => !dropped.has(entry.id));
  for (const entry of asEntries(event.entries)) {
    const index = entries.findIndex((item) => item.id === entry.id);
    if (index >= 0) entries[index] = entry;
    else entries.push(entry);
  }
  const docs = { ...state.docs };
  if (Array.isArray(event.docs)) {
    for (const change of event.docs) {
      if (!isRecord(change) || typeof change.name !== "string") continue;
      docs[change.name] = change.value;
    }
  }
  return {
    cursor: typeof event.seq === "number" ? event.seq : state.cursor,
    entries,
    before: typeof event.before === "string" ? event.before : null,
    docs,
    tasks: mergeTasks(state.tasks, asTasks(event.tasks)),
    livePartial: [],
  };
}

function applyLivePatch(livePartial: LivePartial[], event: HostEvent): LivePartial[] | null {
  if (typeof event.runId !== "string") return null;
  const runId = event.runId;
  const existing = livePartial.find((item) => item.runId === runId);
  const targets: Record<string, string> = existing ? { ...existing.targets } : {};
  if (Array.isArray(event.deltas)) {
    for (const delta of event.deltas) {
      if (!isRecord(delta) || typeof delta.target !== "string") continue;
      const append = typeof delta.append === "string" ? delta.append : "";
      const target = delta.target;
      targets[target] = (targets[target] ?? "") + append;
    }
  }
  if (Array.isArray(event.replace)) {
    for (const item of event.replace) {
      if (!isRecord(item) || typeof item.target !== "string") continue;
      targets[item.target] =
        typeof item.value === "string" ? item.value : JSON.stringify(item.value ?? null);
    }
  }
  const next: LivePartial = {
    runId,
    seq: typeof event.seq === "number" ? event.seq : 0,
    targets,
  };
  return existing
    ? livePartial.map((item) => (item.runId === runId ? next : item))
    : [...livePartial, next];
}

export function applyOpenView(
  state: TuiState,
  result: Record<string, unknown>,
  sessionId: string,
  readOnly = false,
): TuiState {
  const wake = asWake(result.wake) ?? { active: false, at: null };
  const docs = parseDocs(result.docs);
  return {
    ...state,
    screen: "transcript",
    activeSessionId: sessionId,
    readOnly,
    viewId: typeof result.viewId === "string" ? result.viewId : null,
    cursor: typeof result.cursor === "number" ? result.cursor : 0,
    entries: asEntries(result.entries),
    before: typeof result.before === "string" ? result.before : null,
    docs,
    tasks: asTasks(result.tasks),
    wake,
    livePartial: [],
    lastError: null,
    pane: "transcript",
    subagent: null,
    models: [],
    modelsLoaded: false,
    modelsPending: false,
    modelsOk: false,
    modelsError: "",
  };
}

/** 打开子代理会话的只读页签（openView 子会话结果）；不改变父会话活动视图。 */
export function applySubagentOpen(
  state: TuiState,
  result: Record<string, unknown>,
  sessionId: string,
): TuiState {
  const tab: SubagentTab = {
    sessionId,
    viewId: typeof result.viewId === "string" ? result.viewId : null,
    cursor: typeof result.cursor === "number" ? result.cursor : 0,
    entries: asEntries(result.entries),
    before: typeof result.before === "string" ? result.before : null,
    docs: parseDocs(result.docs),
    tasks: asTasks(result.tasks),
    wake: asWake(result.wake) ?? { active: false, at: null },
    livePartial: [],
  };
  return { ...state, subagent: tab, lastError: null };
}

export function closeSubagent(state: TuiState): TuiState {
  if (state.subagent === null) return state;
  return { ...state, subagent: null };
}

export function applyEvent(state: TuiState, event: HostEvent): TuiState {
  if (state.subagent !== null && typeof event.session === "string" &&
      event.session === state.subagent.sessionId) {
    const tab = state.subagent;
    if (event.type === "view.commit") {
      if (tab.viewId === null || event.view !== tab.viewId) return state;
      const next = applyCommitToCollections(tab, event);
      return { ...state, subagent: { ...tab, ...next } };
    }
    if (event.type === "live.patch") {
      const livePartial = applyLivePatch(tab.livePartial, event);
      return livePartial === null ? state : { ...state, subagent: { ...tab, livePartial } };
    }
    if (event.type === "live.close") {
      const runId = typeof event.runId === "string" ? event.runId : "";
      return {
        ...state,
        subagent: {
          ...tab,
          livePartial: tab.livePartial.filter((item) => item.runId !== runId),
        },
      };
    }
    if (event.type === "wake") {
      const wake = asWake(event);
      return wake === null ? state : { ...state, subagent: { ...tab, wake } };
    }
    if (event.type === "task.changed") {
      const task = isRecord(event.task) ? asTasks([event.task]) : [];
      return { ...state, subagent: { ...tab, tasks: mergeTasks(tab.tasks, task) } };
    }
  }
  if (event.type === "view.commit") {
    if (state.viewId === null || event.view !== state.viewId) return state;
    if (
      typeof event.session === "string" &&
      state.activeSessionId !== null &&
      event.session !== state.activeSessionId
    ) {
      return state;
    }
    const next = applyCommitToCollections(state, event);
    const events = [...state.events, event].slice(-200);
    return { ...state, ...next, events };
  }

  if (event.type === "live.patch") {
    if (state.activeSessionId !== null && event.session !== state.activeSessionId) return state;
    const livePartial = applyLivePatch(state.livePartial, event);
    return livePartial === null ? state : { ...state, livePartial };
  }

  if (event.type === "live.close") {
    const runId = typeof event.runId === "string" ? event.runId : "";
    return {
      ...state,
      livePartial: state.livePartial.filter((item) => item.runId !== runId),
    };
  }

  if (event.type === "wake") {
    if (state.activeSessionId !== null && event.session !== state.activeSessionId) return state;
    const wake = asWake(event);
    if (wake === null) return state;
    return { ...state, wake };
  }

  if (event.type === "task.changed") {
    if (state.activeSessionId !== null && event.session !== state.activeSessionId) return state;
    const task = isRecord(event.task) ? asTasks([event.task]) : [];
    return { ...state, tasks: mergeTasks(state.tasks, task) };
  }

  if (event.type === "event") {
    if (
      typeof event.session === "string" &&
      state.activeSessionId !== null &&
      event.session !== state.activeSessionId
    ) {
      return state;
    }
    const events = [...state.events, event].slice(-200);
    const name = typeof event.name === "string" ? event.name : "";
    if (name === "login" && isRecord(event.payload)) {
      const eventPayload = event.payload as unknown as LoginBackendEvent;
      if (
        eventPayload.state === "form" ||
        eventPayload.state === "code" ||
        eventPayload.state === "success" ||
        eventPayload.state === "error" ||
        eventPayload.state === "cancelled" ||
        eventPayload.state === "expired"
      ) {
        return {
          ...state,
          events,
          login: applyLoginEvent(state.login, eventPayload),
        };
      }
    }
    if (name === "models" && isRecord(event.payload)) {
      const items = asModels(event.payload.items);
      const ok = event.payload.ok !== false;
      const error = typeof event.payload.error === "string" ? event.payload.error : "";
      return {
        ...state,
        events,
        models: items,
        modelsLoaded: true,
        modelsPending: false,
        modelsOk: ok,
        modelsError: error,
      };
    }
    if (name === "opencode_usage") {
      return { ...state, events, lastUsage: event.payload ?? null };
    }
    return { ...state, events };
  }

  if (event.type === "error") {
    const code = typeof event.code === "string" ? event.code : "error";
    const message = typeof event.message === "string" ? event.message : "";
    return { ...state, lastError: message === "" ? code : `${code}: ${message}` };
  }

  return { ...state, events: [...state.events, event].slice(-200) };
}

export function applyResponse(
  state: TuiState,
  command: string,
  response: SubmitResponse,
  args: Record<string, unknown> = {},
): TuiState {
  if (!response.ok) {
    const error = response.error;
    const message = error ? `${error.code}: ${error.message}` : "unknown error";
    return { ...state, lastError: message };
  }
  const result = response.result ?? {};
  state = { ...state, lastError: null };
  if (command === "listSessions" && Array.isArray(result.sessions)) {
    const sessions = result.sessions.filter(isRecord).map((raw) => ({
      sessionId: String(raw.sessionId ?? ""),
      title: String(raw.title ?? ""),
      cwd: String(raw.cwd ?? ""),
      model: String(raw.model ?? ""),
      updatedAt: typeof raw.updatedAt === "number" ? raw.updatedAt : 0,
      archived: raw.archived === true,
    }));
    return {
      ...state,
      sessions,
      sessionIndex: Math.min(state.sessionIndex, Math.max(0, sessions.length - 1)),
      lastError: null,
    };
  }
  if (command === "openView" || command === "resume") {
    const sessionId =
      typeof args.session === "string"
        ? args.session
        : state.activeSessionId ?? "";
    if (args.asSubagent === true || args.subagent === true) {
      return applySubagentOpen(state, result, sessionId);
    }
    return applyOpenView(state, result, sessionId, args.readOnly === true);
  }
  if (command === "invoke" && args.command === "catalog") {
    return { ...state, modelsPending: true, lastError: null };
  }
  if (command === "loadEarlier" && Array.isArray(result.items)) {
    const items = asEntries(result.items);
    const seen = new Set(state.entries.map((entry) => entry.id));
    return {
      ...state,
      entries: [...items.filter((entry) => !seen.has(entry.id)), ...state.entries],
      before: typeof result.before === "string" ? result.before : null,
    };
  }
  if (command === "fillGap" && Array.isArray(result.items)) {
    const items = asEntries(result.items);
    const seen = new Set(state.entries.map((entry) => entry.id));
    return { ...state, entries: [...state.entries, ...items.filter((e) => !seen.has(e.id))] };
  }
  if (command === "clearPendingGate") {
    return clearPendingGate(state);
  }
  return { ...state, lastError: null };
}

export function clearPendingGate(state: TuiState): TuiState {
  const live = state.docs.live;
  if (!isRecord(live) || !("pendingGate" in live)) return state;
  const nextLive: Record<string, unknown> = { ...live };
  delete nextLive.pendingGate;
  return { ...state, docs: { ...state.docs, live: nextLive } };
}

export interface PendingGate {
  taskId?: string;
  tool?: string;
  args?: unknown;
  key: string;
}

export function pendingGate(state: TuiState): PendingGate | null {
  const live = state.docs.live;
  if (!isRecord(live) || !isRecord(live.pendingGate)) return null;
  const gate = live.pendingGate;
  if (typeof gate.key !== "string") return null;
  return {
    taskId: typeof gate.taskId === "string" ? gate.taskId : undefined,
    tool: typeof gate.tool === "string" ? gate.tool : undefined,
    args: gate.args,
    key: gate.key,
  };
}

export function liveStatus(state: TuiState): string {
  const live = state.docs.live;
  if (isRecord(live) && typeof live.status === "string") return live.status;
  return state.wake.active ? "running" : "idle";
}

export function isBusy(state: TuiState): boolean {
  const status = liveStatus(state);
  return state.wake.active || status === "running" || status === "waiting";
}

export function contextTokens(state: TuiState): number {
  const usage = state.docs.usage;
  if (!isRecord(usage)) return 0;
  if (typeof usage.contextTokens === "number") return usage.contextTokens;
  const input = typeof usage.input === "number" ? usage.input : 0;
  const output = typeof usage.output === "number" ? usage.output : 0;
  return input + output;
}

export function cacheHitRate(state: TuiState): number {
  const usage = state.docs.usage;
  if (!isRecord(usage)) return 0;
  const read = typeof usage.cacheRead === "number" ? usage.cacheRead : 0;
  const input = typeof usage.input === "number" ? usage.input : 0;
  const write = typeof usage.cacheWrite === "number" ? usage.cacheWrite : 0;
  const total = read + input + write;
  return total > 0 ? read / total : 0;
}

export function sessionTitle(state: TuiState): string {
  const meta = state.docs.meta;
  if (isRecord(meta) && typeof meta.title === "string") return meta.title;
  const active = state.sessions.find((item) => item.sessionId === state.activeSessionId);
  return active?.title ?? "Thinking";
}

export interface RunFailureInfo {
  failure: string;
  detail: string;
}

/** live.runFailure + 最近一次模型调用错误（resilience.lastError），用于 UI 明确展示失败。 */
export function runFailureInfo(state: TuiState): RunFailureInfo | null {
  const live = state.docs.live;
  if (!isRecord(live)) return null;
  const failure = typeof live.runFailure === "string" ? live.runFailure : "";
  if (failure === "") return null;
  const resilience = isRecord(live.resilience) ? live.resilience : null;
  const detail =
    resilience !== null && typeof resilience.lastError === "string" ? resilience.lastError : "";
  return { failure, detail };
}

export function activeModelKey(state: TuiState): string {
  const agent = state.docs.agent;
  if (!isRecord(agent)) return "";
  return typeof agent.model === "string" ? agent.model : "";
}

export function modelLabel(state: TuiState): string {
  const agent = state.docs.agent;
  if (!isRecord(agent)) return "";
  const provider = typeof agent.provider === "string" ? agent.provider : "";
  const model = typeof agent.model === "string" ? agent.model : "";
  const effort = typeof agent.effort === "string" ? agent.effort : "";
  return [provider, model, effort !== "" ? `effort:${effort}` : ""].filter((s) => s !== "").join(" / ");
}

export function livePartialText(state: TuiState): string {
  const chunks: string[] = [];
  for (const partial of state.livePartial) {
    const keys = Object.keys(partial.targets)
      .filter((key) => key.endsWith(".text"))
      .sort();
    for (const key of keys) chunks.push(partial.targets[key]);
  }
  return chunks.join("");
}

export function livePartialThinking(state: TuiState): string {
  const chunks: string[] = [];
  for (const partial of state.livePartial) {
    const keys = Object.keys(partial.targets)
      .filter((key) => key.endsWith(".thinking"))
      .sort();
    for (const key of keys) chunks.push(partial.targets[key]);
  }
  return chunks.join("");
}

export function activeSession(state: TuiState): SessionSummary | null {
  if (state.activeSessionId === null) return null;
  return state.sessions.find((item) => item.sessionId === state.activeSessionId) ?? null;
}

/** inbox 文档规范化为队列项（忽略非法项）。 */
export function inboxItems(state: TuiState): InboxItem[] {
  const inbox = state.docs.inbox;
  if (!Array.isArray(inbox)) return [];
  const items: InboxItem[] = [];
  for (const raw of inbox) {
    if (!isRecord(raw)) continue;
    items.push({
      id: String(raw.id ?? ""),
      kind: String(raw.kind ?? "prompt"),
      content: typeof raw.content === "string" ? raw.content : String(raw.content ?? ""),
      state: typeof raw.state === "string" ? raw.state : "queued",
      seq: typeof raw.seq === "number" ? raw.seq : 0,
    });
  }
  return items;
}

export function togglePane(state: TuiState): TuiState {
  return { ...state, pane: state.pane === "inspect" ? "transcript" : "inspect" };
}

export function setPane(state: TuiState, pane: TuiPane): TuiState {
  return state.pane === pane ? state : { ...state, pane };
}

export function closeLogin(state: TuiState): TuiState {
  if (state.login.kind === "hidden") return state;
  return { ...state, login: emptyLoginState() };
}
