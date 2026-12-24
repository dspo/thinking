// generation@0.1.0：T4.1 基础文本循环（prepare → request → done/idle）。
// 状态全部来自 ctx.session 快照与 journal；不依赖进程内隐藏状态。

import {
  autoCompactThreshold,
  estimateTokens,
  MAX_COMPACTION_CONSECUTIVE_FAILURES,
  MAX_CONSECUTIVE_RAPID_REFILLS,
  microcompactThreshold,
  RAPID_REFILL_TOOL_TURN_THRESHOLD,
} from "../../compaction/src/policy.ts";
import { clampMaxTokensToContext, DEFAULT_MAX_TOKENS } from "../../max_tokens.ts";
import { planMicrocompact } from "../../compaction/src/microcompact.ts";
import { discoverProjectFiles, formatProjectReinjection } from "../../instructions/src/project_context.ts";
import {
  buildPromptState,
  promptTools,
  renderToolListForBody,
  type PromptState,
} from "./prompt_build.ts";
import {
  evaluateReminders,
  initialReminderState,
  type ReminderInputEntry,
} from "../../reminders/src/logic.ts";
import {
  classifyError,
  DEFAULT_RETRY_POLICY,
  retryDelayMs,
  streamedOutputErrorMessage,
} from "./resilience.ts";
import { renderWireBody } from "./render.ts";
import { computeToolDeltas } from "./tool_delta.ts";
import { titleUpdateFor } from "../../misc/src/title.ts";
import { accumulateUsage, estimateEntryTokens } from "../../misc/src/usage.ts";
import { responseFormatFromConfigAndTools } from "../../misc/src/structured.ts";
import {
  maybeRefreshGoUsageAfterRun,
  refreshOpenCodeCredential,
  resolveOpenCodeRoute,
} from "../../providers/opencode/wiring.ts";

const PREAMBLE_TEXT =
  "You are a thinking assistant working inside Thinking, a durable coding agent. Work with the user toward their goals in this workspace, using your own judgment along the way.";

interface DocEnvelope {
  v?: number;
  value?: unknown;
}

interface SnapshotEntry {
  id?: string;
  kind?: string;
  body?: Record<string, unknown>;
  seq?: number;
}

interface SessionSnapshot {
  sessionId?: string;
  seq?: number;
  head?: string | null;
  entries?: Record<string, SnapshotEntry>;
  entryOrder?: string[];
  docs?: Record<string, DocEnvelope | unknown>;
  tasks?: Record<string, Record<string, unknown>>;
  recipes?: Record<string, Record<string, unknown>>;
  effects?: Record<string, unknown>;
  registry?: { name: string; version: string; hash: string }[];
}

function snapshotOf(ctx: StepCtx): SessionSnapshot {
  return (ctx.session ?? {}) as SessionSnapshot;
}

function docValue(ctx: StepCtx, name: string): Record<string, unknown> {
  const docs = snapshotOf(ctx).docs ?? {};
  const envelope = docs[name];
  if (envelope && typeof envelope === "object" && "value" in envelope) {
    const value = (envelope as DocEnvelope).value;
    return value && typeof value === "object" && !Array.isArray(value)
      ? (value as Record<string, unknown>)
      : {};
  }
  return envelope && typeof envelope === "object" && !Array.isArray(envelope)
    ? (envelope as Record<string, unknown>)
    : {};
}

function readPromptState(live: Record<string, unknown>): PromptState | null {
  const raw = live.promptState;
  if (!raw || typeof raw !== "object") return null;
  const record = raw as Record<string, unknown>;
  if (typeof record.systemText !== "string") return null;
  if (!Array.isArray(record.sections) || !Array.isArray(record.tools)) return null;
  return {
    sections: record.sections as PromptState["sections"],
    tools: record.tools as PromptState["tools"],
    systemText: record.systemText,
    toolDeltas: Array.isArray(record.toolDeltas) ? (record.toolDeltas as Record<string, unknown>[]) : [],
    knownTools: record.knownTools && typeof record.knownTools === "object"
      ? (record.knownTools as Record<string, string>)
      : {},
    lastReinjectedCompactionId: typeof record.lastReinjectedCompactionId === "string"
      ? record.lastReinjectedCompactionId
      : "",
    pendingReinject: typeof record.pendingReinject === "string" ? record.pendingReinject : "",
  };
}

function docArray(ctx: StepCtx, name: string): unknown[] {
  const docs = snapshotOf(ctx).docs ?? {};
  const envelope = docs[name];
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as DocEnvelope).value
      : envelope;
  return Array.isArray(value) ? value : [];
}

function orderedEntries(ctx: StepCtx): SnapshotEntry[] {
  const snapshot = snapshotOf(ctx);
  const entries = snapshot.entries ?? {};
  const order = snapshot.entryOrder ?? Object.keys(entries);
  const out: SnapshotEntry[] = [];
  for (const id of order) {
    const entry = entries[id];
    if (entry) out.push(entry);
  }
  return out;
}

function messageText(body: Record<string, unknown> | undefined): string {
  if (!body) return "";
  const message = body.message;
  if (!message || typeof message !== "object") return "";
  const content = (message as Record<string, unknown>).content;
  if (typeof content === "string") return content;
  if (!Array.isArray(content)) return "";
  const parts: string[] = [];
  for (const block of content) {
    if (block && typeof block === "object") {
      const record = block as Record<string, unknown>;
      if (record.type === "text" && typeof record.text === "string") parts.push(record.text);
    }
  }
  return parts.join("");
}

interface WireMessage {
  role: string;
  content: unknown;
}

function requestMessages(entries: SnapshotEntry[]): WireMessage[] {
  const messages: WireMessage[] = [];
  let index = 0;
  while (index < entries.length) {
    const entry = entries[index];
    if (entry.kind === "custom" && entry.body?.customType === "thinking.reminder") {
      const data = entry.body?.data;
      const text = data && typeof data === "object"
        ? (data as Record<string, unknown>).text
        : undefined;
      if (typeof text === "string" && text !== "") messages.push({ role: "user", content: text });
      index += 1;
      continue;
    }
    if (entry.kind === "user") {
      const text = messageText(entry.body);
      if (text !== "") messages.push({ role: "user", content: text });
      index += 1;
      continue;
    }
    if (entry.kind === "assistant") {
      const content = entry.body?.message && typeof entry.body.message === "object"
        ? (entry.body.message as Record<string, unknown>).content
        : undefined;
      if (typeof content === "string") {
        if (content !== "") messages.push({ role: "assistant", content });
      } else if (Array.isArray(content)) {
        const blocks: Record<string, unknown>[] = [];
        for (const raw of content) {
          if (!raw || typeof raw !== "object") continue;
          const block = raw as Record<string, unknown>;
          if (block.type === "text" && typeof block.text === "string" && block.text !== "") {
            blocks.push({ type: "text", text: block.text });
          } else if (block.type === "tool_use") {
            blocks.push({
              type: "tool_use",
              id: block.id,
              name: block.name,
              input: block.input ?? {},
            });
          } else if (block.type === "thinking" && typeof block.thinking === "string") {
            const item: Record<string, unknown> = { type: "thinking", thinking: block.thinking };
            if (typeof block.signature === "string") item.signature = block.signature;
            blocks.push(item);
          }
        }
        if (blocks.length > 0) messages.push({ role: "assistant", content: blocks });
      }
      index += 1;
      continue;
    }
    if (entry.kind === "tool_result") {
      const results: Record<string, unknown>[] = [];
      while (index < entries.length && entries[index].kind === "tool_result") {
        const body = entries[index].body ?? {};
        const item: Record<string, unknown> = {
          type: "tool_result",
          tool_use_id: typeof body.toolUseId === "string" ? body.toolUseId : "",
          content: body.content ?? "",
        };
        if (body.isError === true) item.is_error = true;
        results.push(item);
        index += 1;
      }
      if (results.length > 0) messages.push({ role: "user", content: results });
      continue;
    }
    index += 1;
  }
  return messages;
}

interface LlmConfig {
  url: string;
  wire: string;
  model: string;
  provider: string;
  effort: string;
  maxTokens: number;
  contextWindow: number;
  headers: string[];
  responseFormat?: unknown;
  routeCredential?: string;
}

function llmConfig(ctx: StepCtx): LlmConfig {
  const agent = docValue(ctx, "agent");
  const extra = docValue(ctx, "x.generation.llm");
  const wire = typeof extra.wire === "string" ? extra.wire : typeof agent.wire === "string" ? agent.wire : "anthropic-messages";
  const url = typeof extra.url === "string" ? extra.url : typeof agent.url === "string" ? agent.url : "";
  const model = typeof extra.model === "string" ? extra.model : typeof agent.model === "string" && agent.model !== "" ? agent.model : "mock-model";
  const provider = typeof extra.provider === "string" ? extra.provider : typeof agent.provider === "string" && agent.provider !== "" ? agent.provider : "mock";
  const effortRaw = typeof agent.effort === "string" ? agent.effort : "medium";
  const effort = ["off", "low", "medium", "high", "max"].includes(effortRaw) ? effortRaw : "medium";
  let headers: string[] = ["content-type: application/json"];
  if (Array.isArray(extra.headers)) {
    headers = extra.headers.filter((item): item is string => typeof item === "string");
  }
  let resolvedWire = wire;
  let resolvedModel = model;
  let resolvedProvider = provider;
  let resolvedUrl = url;
  let routeCredential = "";
  let routeMaxTokens: number | undefined = undefined;
  let routeContextWindow: number | undefined = undefined;
  if (model.startsWith("opencode-go/") || model.startsWith("opencode/")) {
    const session = (ctx.session ?? {}) as { sessionDir?: unknown };
    const sessionDir = typeof session.sessionDir === "string" ? session.sessionDir : "";
    const resolved = resolveOpenCodeRoute(model, sessionDir);
    if (resolved !== null) {
      routeCredential = resolved.credential;
      resolvedWire = resolved.route.wire ?? resolvedWire;
      resolvedModel = resolved.route.model;
      resolvedProvider = resolved.provider;
      if (typeof resolved.route.maxTokens === "number" &&
          Number.isFinite(resolved.route.maxTokens) && resolved.route.maxTokens > 0) {
        routeMaxTokens = Math.floor(resolved.route.maxTokens);
      }
      if (typeof resolved.route.contextWindow === "number" &&
          Number.isFinite(resolved.route.contextWindow) && resolved.route.contextWindow > 0) {
        routeContextWindow = Math.floor(resolved.route.contextWindow);
      }
      if (resolved.missingCredential) {
        resolvedUrl = "";
        headers = [];
      } else {
        resolvedUrl = resolved.url;
        headers = resolved.headers;
      }
    }
  }
  const extraMaxTokens = typeof extra.maxTokens === "number" && Number.isFinite(extra.maxTokens) &&
      extra.maxTokens > 0
    ? Math.floor(extra.maxTokens)
    : undefined;
  const agentMaxTokens = typeof agent.maxOutputTokens === "number" &&
      Number.isFinite(agent.maxOutputTokens) && agent.maxOutputTokens > 0
    ? Math.floor(agent.maxOutputTokens)
    : undefined;
  const maxTokens = extraMaxTokens ?? agentMaxTokens ?? routeMaxTokens ?? DEFAULT_MAX_TOKENS;
  const contextWindow =
    routeContextWindow ??
    (typeof agent.contextWindow === "number" && Number.isFinite(agent.contextWindow) &&
        agent.contextWindow > 0
      ? Math.floor(agent.contextWindow)
      : 0);
  let responseFormat: unknown = undefined;
  for (const key of ["responseFormat", "structuredOutput", "outputSchema"]) {
    if (extra[key] !== undefined) {
      responseFormat = extra[key];
      break;
    }
    if (agent[key] !== undefined) {
      responseFormat = agent[key];
      break;
    }
  }
  return {
    url: resolvedUrl,
    wire: resolvedWire,
    model: resolvedModel,
    provider: resolvedProvider,
    effort,
    maxTokens,
    contextWindow,
    headers,
    responseFormat,
    routeCredential,
  };
}

function renderBody(cfg: LlmConfig, entries: SnapshotEntry[], promptState: PromptState): string {
  const responseFormat = responseFormatFromConfigAndTools(
    cfg.responseFormat,
    promptState.tools,
  );
  const inputTokens = estimateCompactionTokens(entries) +
      estimateTokens(promptState.systemText) +
      estimateTokens(JSON.stringify(promptState.tools ?? []));
  const maxTokens = clampMaxTokensToContext(cfg.contextWindow, inputTokens, cfg.maxTokens);
  return renderWireBody({
    wire: cfg.wire,
    model: cfg.model,
    provider: cfg.provider,
    effort: cfg.effort,
    maxTokens,
    systemText: promptState.systemText,
    tools: promptState.tools,
    entries,
    toolDeltas: promptState.toolDeltas,
    reinject: promptState.pendingReinject,
    responseFormat,
  });
}

function nextSeqOf(ctx: StepCtx): number {
  if (typeof ctx.currentSeq === "function") {
    const current = Number(ctx.currentSeq());
    if (Number.isFinite(current) && current >= 0) return current + 1;
  }
  return Number(snapshotOf(ctx).seq ?? 0) + 1;
}

function writeRecipe(
  ctx: StepCtx,
  entries: SnapshotEntry[],
  cfg: LlmConfig,
  runId: string,
  promptState: PromptState,
): string {
  if (cfg.url === "") return "";
  const body = renderBody(cfg, entries, promptState);
  const bodyHash = ctx.hash64(body);
  const snapshot = snapshotOf(ctx);
  const seq = nextSeqOf(ctx);
  const recipeId = `r-${seq}-0`;
  const sections = promptState.sections.map((section) => ({ name: section.name, hash: section.hash }));
  const tools = promptState.tools.map((tool) => ({ name: tool.name, hash: tool.hash }));
  ctx.draftOp({
    op: "recipe",
    v: 1,
    model: cfg.model,
    provider: cfg.provider,
    wire: cfg.wire,
    effort: cfg.effort,
    sections,
    tools,
    toolDeltas: promptState.toolDeltas,
    cacheBreakpoints: ["system-end", "tools-last", "last-user-end"],
    contextHead: null,
    registrySnapshot: Array.isArray(snapshot.registry) ? snapshot.registry : [],
    bodyHash,
    url: cfg.url,
    headers: cfg.headers,
  });
  ctx.setDoc("prompt", 1, {
    recipeId,
    sections: promptState.sections.map((section) => ({
      name: section.name,
      origin: section.origin,
      hash: section.hash,
    })),
    tools: promptState.tools.map((tool) => ({
      name: tool.name,
      origin: tool.origin,
      hash: tool.hash,
    })),
    missing: [],
  });
  void runId;
  return recipeId;
}

function latestRecipe(ctx: StepCtx): Record<string, unknown> | null {
  const recipes = snapshotOf(ctx).recipes ?? {};
  let best: Record<string, unknown> | null = null;
  let bestSeq = -1;
  for (const value of Object.values(recipes)) {
    if (!value || typeof value !== "object") continue;
    const seq = typeof value.seq === "number" ? value.seq : 0;
    if (seq >= bestSeq) {
      bestSeq = seq;
      best = value;
    }
  }
  return best;
}

function usageNumber(value: unknown): number {
  return typeof value === "number" && Number.isFinite(value) ? value : 0;
}

interface CompactionState {
  consecutiveFailures: number;
  consecutiveRapidRefills: number;
  disabledByFailures: boolean;
  pendingTaskId: string;
  lastSuccessSeq: number;
}

function initialCompactionState(): CompactionState {
  return {
    consecutiveFailures: 0,
    consecutiveRapidRefills: 0,
    disabledByFailures: false,
    pendingTaskId: "",
    lastSuccessSeq: 0,
  };
}

function readCompactionState(live: Record<string, unknown>): CompactionState {
  const raw = live.compaction;
  const base = initialCompactionState();
  if (!raw || typeof raw !== "object") return base;
  const record = raw as Record<string, unknown>;
  return {
    consecutiveFailures: typeof record.consecutiveFailures === "number" ? record.consecutiveFailures : 0,
    consecutiveRapidRefills: typeof record.consecutiveRapidRefills === "number" ? record.consecutiveRapidRefills : 0,
    disabledByFailures: record.disabledByFailures === true,
    pendingTaskId: typeof record.pendingTaskId === "string" ? record.pendingTaskId : "",
    lastSuccessSeq: typeof record.lastSuccessSeq === "number" ? record.lastSuccessSeq : 0,
  };
}

function latestCompactionEntry(entries: SnapshotEntry[]): SnapshotEntry | null {
  for (let i = entries.length - 1; i >= 0; i -= 1) {
    if (entries[i].kind === "compaction") return entries[i];
  }
  return null;
}

function activeEntriesForCompaction(entries: SnapshotEntry[]): SnapshotEntry[] {
  const compaction = latestCompactionEntry(entries);
  if (compaction === null) return entries;
  const head = compaction.body?.head;
  if (typeof head !== "string") return entries;
  const index = entries.findIndex((entry) => entry.id === head);
  if (index < 0) return entries;
  return entries.slice(index).filter((entry) => entry.kind !== "compaction");
}

function entryApproxText(entry: SnapshotEntry): string {
  const body = entry.body ?? {};
  if (entry.kind === "user" || entry.kind === "assistant") {
    const message = body.message;
    if (message && typeof message === "object") {
      const content = (message as Record<string, unknown>).content;
      if (typeof content === "string") return content;
      if (Array.isArray(content)) return JSON.stringify(content);
    }
    return JSON.stringify(body);
  }
  if (entry.kind === "tool_result") {
    const content = body.content;
    if (typeof content === "string") return content;
    return JSON.stringify(content ?? "");
  }
  return JSON.stringify(body);
}

function estimateCompactionTokens(entries: SnapshotEntry[]): number {
  let chars = 0;
  for (const entry of activeEntriesForCompaction(entries)) chars += entryApproxText(entry).length;
  const compaction = latestCompactionEntry(entries);
  if (compaction !== null && typeof compaction.body?.summary === "string") {
    chars += (compaction.body.summary as string).length;
  }
  return chars === 0 ? 0 : Math.ceil(chars / 4);
}

function toolTurnsAfterSeq(entries: SnapshotEntry[], seq: number): number {
  let turns = 0;
  for (const entry of entries) {
    if (entry.kind !== "assistant" || typeof entry.seq !== "number" || entry.seq <= seq) continue;
    const message = entry.body?.message;
    if (!message || typeof message !== "object") continue;
    const content = (message as Record<string, unknown>).content;
    if (Array.isArray(content) && content.some((block) =>
      block && typeof block === "object" && (block as Record<string, unknown>).type === "tool_use")) {
      turns += 1;
    }
  }
  return turns;
}

async function prepare(ctx: StepCtx): Promise<Outcome> {
  const snapshot = snapshotOf(ctx);
  let live = docValue(ctx, "live");
  const cfg = llmConfig(ctx);
  const inbox = docArray(ctx, "inbox").map((item) =>
    item && typeof item === "object" ? { ...(item as Record<string, unknown>) } : item,
  );
  let runId = typeof live.runId === "string" ? live.runId : "";
  let entries = orderedEntries(ctx);

  if (runId === "") {
    const index = inbox.findIndex(
      (item) => item && typeof item === "object" && (item as Record<string, unknown>).state === "queued",
    );
    if (index < 0) {
      ctx.setDoc("live", 1, { status: "idle", tools: [] });
      return { kind: "done", result: { empty: true } };
    }
    const item = inbox[index] as Record<string, unknown>;
    item.state = "delivered";
    inbox[index] = item;
    const text = typeof item.content === "string" ? item.content : String(item.content ?? "");
    runId = "run-" + ctx.sha256(`${ctx.sessionId}:${Number(snapshot.seq ?? 0)}`).slice(0, 8);
    ctx.appendEntry("user", { message: { role: "user", content: text } });
    ctx.setDoc("inbox", 1, inbox);
    const freshPrompt = await buildPromptState(ctx);
    const freshLive: Record<string, unknown> = {
      ...live,
      runId,
      status: "running",
      tools: [],
      compaction: initialCompactionState(),
      promptState: freshPrompt,
      reminders: initialReminderState(),
      runStartSeq: Number(snapshot.seq ?? 0),
    };
    delete freshLive.runFailure;
    delete freshLive.pendingGate;
    live = freshLive;
    ctx.setDoc("live", 1, live);
    entries = [
      ...entries,
      {
        id: "pending-user",
        kind: "user",
        body: { message: { role: "user", content: text } },
      },
    ];
  } else {
    // 活动 run 的请求边界：drain 已排队的 steer（FIFO）。
    let inboxChanged = false;
    for (let index = 0; index < inbox.length; index += 1) {
      const raw = inbox[index];
      if (!raw || typeof raw !== "object") continue;
      const item = raw as Record<string, unknown>;
      if (item.state !== "queued" || item.kind !== "steer") continue;
      item.state = "delivered";
      inbox[index] = item;
      const text = typeof item.content === "string" ? item.content : String(item.content ?? "");
      ctx.appendEntry("user", { message: { role: "user", content: text } });
      entries = [
        ...entries,
        { id: `pending-steer-${index}`, kind: "user", body: { message: { role: "user", content: text } } },
      ];
      inboxChanged = true;
    }
    if (inboxChanged) ctx.setDoc("inbox", 1, inbox);
  }

  if (runId !== "" && readPromptState(live) === null) {
    const built = await buildPromptState(ctx);
    live = { ...live, promptState: built };
    ctx.setDoc("live", 1, live);
  }
  let promptState = readPromptState(live);
  if (promptState === null) {
    promptState = await buildPromptState(ctx);
    live = { ...live, promptState };
  }
  const currentTools = promptTools(ctx);
  const delta = computeToolDeltas(promptState.knownTools, currentTools);
  if (delta.blocks.length > 0) {
    promptState = {
      ...promptState,
      knownTools: delta.knownTools,
      toolDeltas: [...promptState.toolDeltas, ...delta.blocks],
    };
    live = { ...live, promptState };
    ctx.setDoc("live", 1, live);
  }
  if (cfg.url === "") {
    ctx.setDoc("live", 1, {
      ...live,
      runId: null,
      status: "idle",
      tools: [],
      runFailure: "no_model",
    });
    return { kind: "failed", error: "no_model" };
  }

  let compaction = readCompactionState(live);
  if (compaction.pendingTaskId !== "") {
    const task = snapshot.tasks?.[compaction.pendingTaskId];
    if (task && typeof task.status === "string" && (task.status === "done" || task.status === "failed")) {
      const finishedId = compaction.pendingTaskId;
      compaction.pendingTaskId = "";
      if (task.status === "done") {
        compaction.consecutiveFailures = 0;
        const latest = latestCompactionEntry(entries);
        if (latest !== null && typeof latest.seq === "number") {
          compaction.lastSuccessSeq = latest.seq;
        }
        if (live.resilience && typeof live.resilience === "object") {
          live = {
            ...live,
            resilience: { ...(live.resilience as Record<string, unknown>), forceCompact: false },
          };
        }
        void finishedId;
      } else {
        compaction.consecutiveFailures += 1;
        if (compaction.consecutiveFailures >= MAX_COMPACTION_CONSECUTIVE_FAILURES) {
          compaction.disabledByFailures = true;
          ctx.emit("compaction_disabled", { failures: compaction.consecutiveFailures });
        }
      }
      live = { ...live, compaction };
      ctx.setDoc("live", 1, live);
    }
  }

  if (compaction.pendingTaskId === "") {
    const latest = latestCompactionEntry(orderedEntries(ctx));
    if (latest !== null && typeof latest.id === "string" &&
        promptState.lastReinjectedCompactionId !== latest.id) {
      const files = discoverProjectFiles(ctx);
      const text = formatProjectReinjection(files);
      if (text !== undefined) {
        promptState = {
          ...promptState,
          pendingReinject: text,
          lastReinjectedCompactionId: latest.id,
        };
      } else {
        promptState = { ...promptState, lastReinjectedCompactionId: latest.id };
      }
      live = { ...live, promptState };
      ctx.setDoc("live", 1, live);
    }
  }
  const configDoc = docValue(ctx, "x.compaction");
  const agentDoc = docValue(ctx, "agent");
  const window = typeof agentDoc.contextWindow === "number"
    ? agentDoc.contextWindow
    : typeof configDoc.window === "number" ? configDoc.window : 100000;
  const budgetCfg = {
    reserveTokens: typeof configDoc.reserveTokens === "number" ? configDoc.reserveTokens : 0,
    maxOutputTokens: typeof agentDoc.maxOutputTokens === "number"
      ? agentDoc.maxOutputTokens
      : typeof configDoc.maxOutputTokens === "number" ? configDoc.maxOutputTokens : undefined,
  };
  const autoThreshold = typeof configDoc.autoCompactThreshold === "number"
    ? Math.max(0, Math.floor(configDoc.autoCompactThreshold))
    : autoCompactThreshold(window, budgetCfg);
  const microThreshold = typeof configDoc.microcompactThreshold === "number"
    ? Math.max(0, Math.floor(configDoc.microcompactThreshold))
    : microcompactThreshold(autoThreshold);
  let estimate = estimateCompactionTokens(entries);
  if (microThreshold > 0 && estimate > microThreshold) {
    const existingEdits = new Set<string>();
    for (const entry of entries) {
      if (entry.kind === "context_edit" && typeof entry.body?.target === "string") {
        existingEdits.add(entry.body.target as string);
      }
    }
    const plan = planMicrocompact(entries, existingEdits);
    for (const edit of plan.edits) {
      ctx.appendEntry("context_edit", { target: edit.target, replacement: edit.replacement });
    }
    estimate = Math.max(0, estimate - plan.savingsTokens);
  }
  const resilienceRecord = live.resilience && typeof live.resilience === "object"
    ? (live.resilience as Record<string, unknown>)
    : {};
  const forceCompact = resilienceRecord.forceCompact === true;
  if (forceCompact && compaction.disabledByFailures) {
    live = {
      ...live,
      runId: null,
      status: "idle",
      runFailure: "model_error",
      compaction,
      promptState,
      resilience: { ...resilienceRecord, forceCompact: false },
    };
    ctx.setDoc("live", 1, live);
    return { kind: "failed", error: "overflow_compaction_failed" };
  }
  if (!compaction.disabledByFailures && (estimate > autoThreshold || forceCompact)) {
    let allowCreate = true;
    if (!forceCompact && compaction.lastSuccessSeq > 0) {
      const turns = toolTurnsAfterSeq(orderedEntries(ctx), compaction.lastSuccessSeq);
      if (turns < RAPID_REFILL_TOOL_TURN_THRESHOLD) {
        compaction.consecutiveRapidRefills += 1;
        if (compaction.consecutiveRapidRefills >= MAX_CONSECUTIVE_RAPID_REFILLS) {
          compaction.disabledByFailures = true;
          allowCreate = false;
          ctx.emit("compaction_disabled", { rapidRefills: compaction.consecutiveRapidRefills });
        }
      } else {
        compaction.consecutiveRapidRefills = 0;
      }
    }
    if (allowCreate) {
      const compactId = `t-${nextSeqOf(ctx)}-0`;
      compaction.pendingTaskId = compactId;
      live = { ...live, compaction, promptState };
      ctx.setDoc("live", 1, live);
      ctx.draftOp({
        op: "task",
        type: "create",
        id: compactId,
        name: "compact",
        version: "0.1.0",
        phase: "run",
        owner: ctx.taskId,
        checkpoint: {},
      });
      return { kind: "waiting", waitingOn: ["task:" + compactId] };
    }
  }
  const reminderState = live.reminders && typeof live.reminders === "object"
    ? (live.reminders as typeof live.reminders)
    : initialReminderState();
  const reminderWindow = typeof agentDoc.contextWindow === "number"
    ? agentDoc.contextWindow
    : typeof configDoc.window === "number" ? configDoc.window : 100000;
  const reminderResult = evaluateReminders(
    reminderState as never,
    entries as unknown as ReminderInputEntry[],
    { window: reminderWindow, estimateTokens: estimateCompactionTokens(entries) },
  );
  if (reminderResult.reminders.length > 0 || reminderResult.events.length > 0) {
    live = { ...live, reminders: reminderResult.state };
    for (const event of reminderResult.events) ctx.emit(event.type, event.payload);
    for (let i = 0; i < reminderResult.reminders.length; i += 1) {
      const reminder = reminderResult.reminders[i];
      ctx.appendEntry("custom", {
        customType: "thinking.reminder",
        data: { kind: reminder.kind, text: reminder.text },
      });
      entries = [
        ...entries,
        {
          id: `pending-reminder-${i}`,
          kind: "custom",
          body: { customType: "thinking.reminder", data: { kind: reminder.kind, text: reminder.text } },
        },
      ];
    }
  } else {
    live = { ...live, reminders: reminderResult.state };
  }
  live = { ...live, compaction, promptState };
  ctx.setDoc("live", 1, live);
  writeRecipe(ctx, entries, cfg, runId, promptState);
  return {
    kind: "yield",
    nextPhase: "request",
    checkpoint: { effectBase: ctx.nextEffectOrdinal("request") },
  };
}

async function request(ctx: StepCtx): Promise<Outcome> {
  let live = docValue(ctx, "live");
  const cfg = llmConfig(ctx);
  let promptState = readPromptState(live);
  if (promptState === null) {
    promptState = await buildPromptState(ctx);
    live = { ...live, promptState };
  }
  const runId = typeof live.runId === "string" ? live.runId : "";
  if (runId === "" || cfg.url === "") {
    ctx.setDoc("live", 1, { ...live, runId: null, status: "idle", runFailure: "no_model" });
    return { kind: "failed", error: "no_model" };
  }
  const recipe = latestRecipe(ctx);
  const body = renderBody(cfg, orderedEntries(ctx), promptState);
  if (promptState.pendingReinject !== "") {
    promptState = { ...promptState, pendingReinject: "" };
    live = { ...live, promptState };
  }
  const bodyHash = ctx.hash64(body);
  const recipeHash = recipe && typeof recipe.bodyHash === "string" ? recipe.bodyHash : "";
  if (recipeHash !== "" && recipeHash !== bodyHash) {
    ctx.setDoc("live", 1, { ...live, runId: null, status: "idle", runFailure: "model_error" });
    return { kind: "failed", error: "recipe_bytes_mismatch" };
  }
  const recipeUrl =
    recipe && typeof recipe.url === "string" && recipe.url !== "" ? recipe.url : cfg.url;
  const recipeHeaders =
    recipe && Array.isArray(recipe.headers)
      ? recipe.headers.filter((item): item is string => typeof item === "string")
      : cfg.headers;
  const routeBacked = cfg.routeCredential !== undefined && cfg.routeCredential !== "";
  const url = routeBacked ? cfg.url : recipeUrl;
  const headers = routeBacked ? cfg.headers : recipeHeaders;
  const resilience: Record<string, unknown> =
    live.resilience && typeof live.resilience === "object"
      ? { ...(live.resilience as Record<string, unknown>) }
      : { attempts: 0, authRetried: false, forceCompact: false, lastError: "", lastDelayMs: 0 };
  const effect = await ctx.effect(
    "llm.stream",
    { wire: cfg.wire, url, headers, body, model: cfg.model, provider: cfg.provider },
    { class: "idempotent" },
  );
  const failModel = (error: string, runFailure = "model_error"): Outcome => {
    live = { ...live, runId: null, status: "idle", runFailure };
    ctx.setDoc("live", 1, live);
    return { kind: "failed", error };
  };
  const effectFailed = !effect || !effect.ok;
  const response = effect && effect.ok
    ? (effect.value as Record<string, unknown> | null)
    : null;
  if (effectFailed || !response || response.ok !== true) {
    const errorMsg = effectFailed
      ? (effect && !effect.ok ? effect.error : "effect_failed")
      : (response && typeof response.error === "string" ? response.error : "model_error");
    const status = response && typeof response.status === "number" ? response.status : undefined;
    const errorType = response && typeof response.errorClass === "string" ? response.errorClass : undefined;
    const errorBody = response ? response.errorBody : undefined;
    const streamedOutput = response !== null && response.streamedOutput === true;
    if (status === 401 && cfg.provider.startsWith("opencode")) {
      if (resilience.authRetried !== true) {
        if (cfg.routeCredential !== undefined && cfg.routeCredential !== "") {
          await refreshOpenCodeCredential(cfg.routeCredential);
        }
        live = {
          ...live,
          resilience: { ...resilience, authRetried: true, lastError: errorMsg },
        };
        ctx.setDoc("live", 1, live);
        return {
          kind: "yield",
          nextPhase: "request",
          checkpoint: { effectBase: ctx.nextEffectOrdinal("request") },
        };
      }
      ctx.emit("login", { state: "expired", provider: cfg.provider });
      live = { ...live, resilience: { ...resilience, authRetried: false, lastError: errorMsg } };
      return failModel(errorMsg);
    }
    const cls = classifyError(errorMsg, status, errorType, errorBody);
    if (cls === "overflow") {
      live = {
        ...live,
        resilience: { ...resilience, forceCompact: true, lastError: errorMsg },
      };
      ctx.setDoc("live", 1, live);
      return {
        kind: "yield",
        nextPhase: "prepare",
        checkpoint: { effectBase: ctx.nextEffectOrdinal("prepare") },
      };
    }
    if (cls === "retryable" && !streamedOutput) {
      const attempts =
        typeof resilience.attempts === "number" && Number.isFinite(resilience.attempts)
          ? Math.max(0, Math.floor(resilience.attempts))
          : 0;
      if (attempts < DEFAULT_RETRY_POLICY.maxRetries) {
        const delay = retryDelayMs(attempts, DEFAULT_RETRY_POLICY, () => ctx.random());
        live = {
          ...live,
          resilience: {
            ...resilience,
            attempts: attempts + 1,
            lastDelayMs: delay,
            lastError: errorMsg,
          },
        };
        ctx.setDoc("live", 1, live);
        await ctx.sleep(delay);
        return {
          kind: "yield",
          nextPhase: "request",
          checkpoint: { effectBase: ctx.nextEffectOrdinal("request") },
        };
      }
      live = { ...live, resilience: { ...resilience, attempts, lastError: errorMsg } };
      return failModel(errorMsg);
    }
    if (cls === "retryable" && streamedOutput) {
      const suppressed = streamedOutputErrorMessage(errorMsg);
      ctx.emit("retry_suppressed", {
        reason: "streamed_output",
        error: errorMsg,
        status: status ?? 0,
        provider: cfg.provider,
      });
      live = {
        ...live,
        resilience: { ...resilience, lastError: suppressed, streamedOutput: true },
      };
      return failModel(suppressed);
    }
    live = { ...live, resilience: { ...resilience, lastError: errorMsg } };
    const runFailure = status === 404 ? "no_model" : "model_error";
    return failModel(errorMsg, runFailure);
  }
  live = {
    ...live,
    resilience: { attempts: 0, authRetried: false, forceCompact: false, lastError: "", lastDelayMs: 0 },
  };
  const blocks = Array.isArray(response.blocks) ? response.blocks : [];
  const stopReason = typeof response.stopReason === "string" ? response.stopReason : "";
  const assistantBody: Record<string, unknown> = {
    message: { role: "assistant", content: blocks },
    model: cfg.model,
    provider: cfg.provider,
  };
  if (stopReason !== "") assistantBody.stopReason = stopReason;
  if (response.providerState !== undefined) assistantBody.providerState = response.providerState;
  ctx.appendEntry("assistant", assistantBody);
  const usage = response.usage && typeof response.usage === "object" ? (response.usage as Record<string, unknown>) : {};
  const previous = docValue(ctx, "usage");
  ctx.setDoc("usage", 1, accumulateUsage(previous, usage, ctx.now()));
  const assistantHasText = blocks.some((block) =>
    block && typeof block === "object" && (block as Record<string, unknown>).type === "text" &&
    typeof (block as Record<string, unknown>).text === "string" &&
    ((block as Record<string, unknown>).text as string) !== ""
  );
  const nextMeta = titleUpdateFor(docValue(ctx, "meta"), orderedEntries(ctx), assistantHasText);
  if (nextMeta !== null) ctx.setDoc("meta", 1, nextMeta);
  let contextTokens = 0;
  for (const entry of orderedEntries(ctx)) contextTokens += estimateEntryTokens(entry);
  contextTokens += estimateEntryTokens({ kind: "assistant", body: assistantBody });
  live = { ...live, contextTokens };
  const agentForTurns = docValue(ctx, "agent");
  const maxTurns = typeof agentForTurns.maxTurns === "number" && Number.isFinite(agentForTurns.maxTurns)
    ? Math.floor(agentForTurns.maxTurns)
    : 0;
  if (maxTurns > 0) {
    const runStartSeq = typeof live.runStartSeq === "number" ? live.runStartSeq : 0;
    let assistantTurns = 1;
    for (const entry of orderedEntries(ctx)) {
      if (entry.kind === "assistant" && typeof entry.seq === "number" && entry.seq > runStartSeq) {
        assistantTurns += 1;
      }
    }
    if (assistantTurns >= maxTurns) {
      ctx.setDoc("live", 1, {
        ...live,
        runId: null,
        status: "idle",
        runFailure: "turn_limit",
      });
      return { kind: "failed", error: "turn_limit" };
    }
  }
  const hasToolUse = blocks.some(
    (block) => block && typeof block === "object" && (block as Record<string, unknown>).type === "tool_use",
  );
  if (hasToolUse) {
    const nextLive: Record<string, unknown> = { ...live, status: "running" };
    delete nextLive.runFailure;
    ctx.setDoc("live", 1, nextLive);
    return {
      kind: "yield",
      nextPhase: "tools",
      checkpoint: { effectBase: ctx.nextEffectOrdinal("tools") },
    };
  }
  const text = blocks
    .filter(
      (block) =>
        block && typeof block === "object" && (block as Record<string, unknown>).type === "text" &&
        typeof (block as Record<string, unknown>).text === "string",
    )
    .map((block) => (block as Record<string, unknown>).text as string)
    .join("");
  if (text.trim() === "") {
    ctx.setDoc("live", 1, { ...live, runId: null, status: "idle", runFailure: "nothing_to_answer" });
    return { kind: "failed", error: "nothing_to_answer" };
  }
  // turn 结束：drain 排队的 follow_up（FIFO），有则继续下一轮 prepare。
  const inbox = docArray(ctx, "inbox").map((item) =>
    item && typeof item === "object" ? { ...(item as Record<string, unknown>) } : item,
  );
  let drainedFollowUps = 0;
  for (let index = 0; index < inbox.length; index += 1) {
    const raw = inbox[index];
    if (!raw || typeof raw !== "object") continue;
    const item = raw as Record<string, unknown>;
    if (item.state !== "queued" || item.kind !== "follow_up") continue;
    item.state = "delivered";
    inbox[index] = item;
    const text = typeof item.content === "string" ? item.content : String(item.content ?? "");
    ctx.appendEntry("user", { message: { role: "user", content: text } });
    drainedFollowUps += 1;
  }
  if (drainedFollowUps > 0) {
    ctx.setDoc("inbox", 1, inbox);
    const nextLive: Record<string, unknown> = { ...live, status: "running" };
    delete nextLive.runFailure;
    ctx.setDoc("live", 1, nextLive);
    return {
      kind: "yield",
      nextPhase: "prepare",
      checkpoint: { effectBase: ctx.nextEffectOrdinal("prepare") },
    };
  }
  if (cfg.routeCredential === "opencode-go") {
    await maybeRefreshGoUsageAfterRun(cfg.routeCredential, cfg.model);
  }
  const nextLive: Record<string, unknown> = { ...live, runId: null, status: "idle" };
  delete nextLive.runFailure;
  ctx.setDoc("live", 1, nextLive);
  return { kind: "done", result: { runId, stopReason } };
}

async function tools(ctx: StepCtx): Promise<Outcome> {
  const entries = orderedEntries(ctx);
  const completed = new Set<string>();
  for (const entry of entries) {
    if (entry.kind !== "tool_result") continue;
    const id = entry.body?.toolUseId;
    if (typeof id === "string") completed.add(id);
  }
  const pending: { id: string; name: string; input: unknown }[] = [];
  for (const entry of entries) {
    if (entry.kind !== "assistant") continue;
    const content = entry.body?.message && typeof entry.body.message === "object"
      ? (entry.body.message as Record<string, unknown>).content
      : undefined;
    if (!Array.isArray(content)) continue;
    for (const raw of content) {
      if (!raw || typeof raw !== "object") continue;
      const block = raw as Record<string, unknown>;
      if (block.type !== "tool_use" || typeof block.id !== "string" || typeof block.name !== "string") continue;
      if (completed.has(block.id)) continue;
      pending.push({ id: block.id, name: block.name, input: block.input ?? {} });
    }
  }
  if (pending.length === 0) {
    return {
      kind: "yield",
      nextPhase: "prepare",
      checkpoint: { effectBase: ctx.nextEffectOrdinal("prepare") },
    };
  }
  const nextSeq = nextSeqOf(ctx);
  const waitingOn: string[] = [];
  pending.forEach((call, index) => {
    const childId = `t-${nextSeq}-${index}`;
    ctx.draftOp({
      op: "task",
      type: "create",
      id: childId,
      name: "tool",
      version: "0.1.0",
      phase: "run",
      owner: ctx.taskId,
      checkpoint: { callId: call.id, name: call.name, args: call.input },
    });
    waitingOn.push("task:" + childId);
  });
  return { kind: "waiting", waitingOn };
}

export default defineExtension({
  name: "generation",
  version: "0.1.0",
  descriptions: { summary: "Core generation task loop (basic text)." },
  tasks: [
    {
      name: "generation",
      version: "0.1.0",
      phases: {
        prepare,
        request,
        tools,
      },
    },
  ],
});
