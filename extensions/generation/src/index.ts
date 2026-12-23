// generation@1.0.0：T4.1 基础文本循环（prepare → request → done/idle）。
// 状态全部来自 ctx.session 快照与 journal；不依赖进程内隐藏状态。

const PREAMBLE_TEXT =
  "You are a thinking assistant working inside Thinking, a durable coding agent. Work with the user toward their goals in this workspace, using your own judgment along the way.";
const DEFAULT_MAX_TOKENS = 1024;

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

function requestMessages(entries: SnapshotEntry[]): { role: string; content: string }[] {
  const messages: { role: string; content: string }[] = [];
  for (const entry of entries) {
    if (entry.kind === "user" || entry.kind === "assistant") {
      const text = messageText(entry.body);
      if (text !== "") {
        messages.push({ role: entry.kind === "user" ? "user" : "assistant", content: text });
      }
    }
  }
  return messages;
}

interface LlmConfig {
  url: string;
  wire: string;
  model: string;
  provider: string;
  effort: string;
  headers: string[];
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
  return { url, wire, model, provider, effort, headers };
}

function renderBody(cfg: LlmConfig, entries: SnapshotEntry[]): string {
  return JSON.stringify({
    model: cfg.model,
    max_tokens: DEFAULT_MAX_TOKENS,
    stream: true,
    system: PREAMBLE_TEXT,
    messages: requestMessages(entries),
  });
}

function nextSeqOf(ctx: StepCtx): number {
  return Number(snapshotOf(ctx).seq ?? 0) + 1;
}

function writeRecipe(
  ctx: StepCtx,
  entries: SnapshotEntry[],
  cfg: LlmConfig,
  runId: string,
): string {
  if (cfg.url === "") return "";
  const body = renderBody(cfg, entries);
  const bodyHash = ctx.hash64(body);
  const sectionHash = ctx.hash64(PREAMBLE_TEXT);
  const snapshot = snapshotOf(ctx);
  const seq = nextSeqOf(ctx);
  const recipeId = `r-${seq}-0`;
  const sections = [{ name: "preamble", hash: sectionHash }];
  const tools: unknown[] = [];
  ctx.draftOp({
    op: "recipe",
    v: 1,
    model: cfg.model,
    provider: cfg.provider,
    wire: cfg.wire,
    effort: cfg.effort,
    sections,
    tools,
    toolDeltas: [],
    cacheBreakpoints: ["system-end", "tools-last", "last-user-end"],
    contextHead: null,
    registrySnapshot: Array.isArray(snapshot.registry) ? snapshot.registry : [],
    bodyHash,
    url: cfg.url,
    headers: cfg.headers,
  });
  ctx.setDoc("prompt", 1, {
    recipeId,
    sections: [{ name: "preamble", origin: "builtin", hash: sectionHash }],
    tools: [],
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

async function prepare(ctx: StepCtx): Promise<Outcome> {
  const snapshot = snapshotOf(ctx);
  const live = docValue(ctx, "live");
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
    ctx.setDoc("live", 1, { ...live, runId, status: "running", tools: [] });
    entries = [
      ...entries,
      {
        id: "pending-user",
        kind: "user",
        body: { message: { role: "user", content: text } },
      },
    ];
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
  writeRecipe(ctx, entries, cfg, runId);
  return { kind: "yield", nextPhase: "request" };
}

async function request(ctx: StepCtx): Promise<Outcome> {
  const live = docValue(ctx, "live");
  const cfg = llmConfig(ctx);
  const runId = typeof live.runId === "string" ? live.runId : "";
  if (runId === "" || cfg.url === "") {
    ctx.setDoc("live", 1, { ...live, runId: null, status: "idle", tools: [], runFailure: "no_model" });
    return { kind: "failed", error: "no_model" };
  }
  const recipe = latestRecipe(ctx);
  const body = renderBody(cfg, orderedEntries(ctx));
  const bodyHash = ctx.hash64(body);
  const recipeHash = recipe && typeof recipe.bodyHash === "string" ? recipe.bodyHash : "";
  if (recipeHash !== "" && recipeHash !== bodyHash) {
    ctx.setDoc("live", 1, { ...live, runId: null, status: "idle", tools: [], runFailure: "model_error" });
    return { kind: "failed", error: "recipe_bytes_mismatch" };
  }
  const url = recipe && typeof recipe.url === "string" && recipe.url !== "" ? recipe.url : cfg.url;
  const headers =
    recipe && Array.isArray(recipe.headers) ? recipe.headers.filter((item): item is string => typeof item === "string") : cfg.headers;
  const effect = await ctx.effect(
    "llm.stream",
    { wire: cfg.wire, url, headers, body, model: cfg.model, provider: cfg.provider },
    { class: "idempotent" },
  );
  const failure = (error: string): Outcome => {
    ctx.setDoc("live", 1, { ...live, runId: null, status: "idle", tools: [], runFailure: "model_error" });
    return { kind: "failed", error };
  };
  if (!effect || !effect.ok) return failure("model_error");
  const response = effect.value as Record<string, unknown> | null;
  if (!response || response.ok !== true) {
    const error = response && typeof response.error === "string" ? response.error : "model_error";
    return failure(error === "no_model" ? "no_model" : "model_error");
  }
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
  ctx.setDoc("usage", 1, {
    input: usageNumber(previous.input) + usageNumber(usage.input),
    output: usageNumber(previous.output) + usageNumber(usage.output),
    cacheRead: usageNumber(previous.cacheRead) + usageNumber(usage.cacheRead),
    cacheWrite: usageNumber(previous.cacheWrite) + usageNumber(usage.cacheWrite),
    updatedAt: ctx.now(),
  });
  const hasToolUse = blocks.some(
    (block) => block && typeof block === "object" && (block as Record<string, unknown>).type === "tool_use",
  );
  if (hasToolUse) {
    ctx.setDoc("live", 1, { ...live, runId: null, status: "idle", tools: [], runFailure: "model_error" });
    return { kind: "failed", error: "tool_execution_not_configured" };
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
    ctx.setDoc("live", 1, { ...live, runId: null, status: "idle", tools: [], runFailure: "nothing_to_answer" });
    return { kind: "failed", error: "nothing_to_answer" };
  }
  const nextLive: Record<string, unknown> = { ...live, runId: null, status: "idle", tools: [] };
  delete nextLive.runFailure;
  ctx.setDoc("live", 1, nextLive);
  return { kind: "done", result: { runId, stopReason } };
}

export default defineExtension({
  name: "generation",
  version: "1.0.0",
  descriptions: { summary: "Core generation task loop (basic text)." },
  tasks: [
    {
      name: "generation",
      version: "1.0.0",
      phases: {
        prepare,
        request,
      },
    },
  ],
});
