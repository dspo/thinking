import { renderWireBody } from "../../generation/src/render.ts";
import { clampMaxTokensToContext, DEFAULT_MAX_TOKENS } from "../../max_tokens.ts";
import { resolveOpenCodeRoute } from "../../providers/opencode/wiring.ts";
import { autoCompactThreshold, estimateTokens } from "./policy.ts";
import { SUMMARIZATION_PROMPT, SUMMARIZATION_SYSTEM_PROMPT } from "./summarize.ts";

interface DocEnvelope {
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
  sessionDir?: string;
  seq?: number;
  entries?: Record<string, SnapshotEntry>;
  entryOrder?: string[];
  docs?: Record<string, DocEnvelope | unknown>;
}

function snapshotOf(ctx: StepCtx): SessionSnapshot {
  return (ctx.session ?? {}) as SessionSnapshot;
}

function docValue(ctx: StepCtx, name: string): Record<string, unknown> {
  const envelope = snapshotOf(ctx).docs?.[name];
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as DocEnvelope).value
      : envelope;
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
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

function activeEntries(entries: SnapshotEntry[]): SnapshotEntry[] {
  let start = 0;
  for (let i = entries.length - 1; i >= 0; i -= 1) {
    if (entries[i].kind === "compaction") {
      const head = entries[i].body?.head;
      const headIndex = typeof head === "string" ? entries.findIndex((e) => e.id === head) : -1;
      start = headIndex >= 0 ? headIndex : 0;
      break;
    }
  }
  return entries.slice(start).filter((e) => e.kind !== "compaction");
}

function textOfContent(content: unknown): string {
  if (typeof content === "string") return content;
  if (!Array.isArray(content)) return "";
  const parts: string[] = [];
  for (const raw of content) {
    if (!raw || typeof raw !== "object") continue;
    const block = raw as Record<string, unknown>;
    if (block.type === "text" && typeof block.text === "string") parts.push(block.text);
    else if (block.type === "thinking" && typeof block.thinking === "string") parts.push(block.thinking);
    else if (block.type === "image") parts.push("[image]");
  }
  return parts.join("");
}

function entryText(entry: SnapshotEntry): string {
  const body = entry.body ?? {};
  if (entry.kind === "user" || entry.kind === "assistant") {
    const message = body.message;
    if (message && typeof message === "object") {
      const content = (message as Record<string, unknown>).content;
      return textOfContent(content);
    }
    return "";
  }
  if (entry.kind === "tool_result") {
    const name = typeof body.name === "string" ? body.name : "tool_result";
    const id = typeof body.toolUseId === "string" ? body.toolUseId : "";
    const isError = body.isError === true ? " (error)" : "";
    return `${name} ${id}${isError}: ${textOfContent(body.content)}`;
  }
  if (entry.kind === "custom") {
    const type = typeof body.customType === "string" ? body.customType : "custom";
    return `[custom ${type}] ${JSON.stringify(body.data ?? {})}`;
  }
  return "";
}

function transcriptOf(entries: SnapshotEntry[]): string {
  const parts: string[] = [];
  for (const entry of activeEntries(entries)) {
    if (entry.kind === "context_edit" || entry.kind === "usage") continue;
    const text = entryText(entry);
    if (text.trim() === "") continue;
    parts.push(`[${entry.kind ?? "entry"}]\n${text}`);
  }
  return parts.join("\n\n").slice(0, 400000);
}

function firstKeptEntryId(entries: SnapshotEntry[]): string {
  for (let i = entries.length - 1; i >= 0; i -= 1) {
    const kind = entries[i].kind;
    if (kind === "user" || kind === "assistant" || kind === "tool_result") {
      const id = entries[i].id;
      return typeof id === "string" ? id : "";
    }
  }
  const lastId = entries.length > 0 ? entries[entries.length - 1].id : undefined;
  return typeof lastId === "string" ? lastId : "";
}

function previousSummary(entries: SnapshotEntry[]): string {
  for (let i = entries.length - 1; i >= 0; i -= 1) {
    if (entries[i].kind === "compaction") {
      const summary = entries[i].body?.summary;
      return typeof summary === "string" ? summary : "";
    }
  }
  return "";
}

async function compactRun(ctx: StepCtx): Promise<Outcome> {
  const entries = orderedEntries(ctx);
  const agent = docValue(ctx, "agent");
  const extra = docValue(ctx, "x.generation.llm");
  const config = docValue(ctx, "x.compaction");
  let contextWindow = typeof agent.contextWindow === "number" && Number.isFinite(agent.contextWindow) &&
      agent.contextWindow > 0
    ? Math.floor(agent.contextWindow)
    : typeof config.window === "number" && Number.isFinite(config.window) && config.window > 0
      ? Math.floor(config.window) : 0;
  const budgetCfg = {
    reserveTokens: typeof config.reserveTokens === "number" ? config.reserveTokens : 0,
    maxOutputTokens: typeof agent.maxOutputTokens === "number" ? agent.maxOutputTokens
      : typeof config.maxOutputTokens === "number" ? config.maxOutputTokens : undefined,
  };
  {
    const initialWindow = contextWindow > 0 ? contextWindow : 100000;
    void autoCompactThreshold(initialWindow, budgetCfg);
  }
  const model = typeof extra.model === "string" ? extra.model
    : typeof agent.model === "string" && agent.model !== "" ? agent.model : "mock-model";
  const provider = typeof extra.provider === "string" ? extra.provider
    : typeof agent.provider === "string" && agent.provider !== "" ? agent.provider : "mock";
  const wire = typeof extra.wire === "string" ? extra.wire
    : typeof agent.wire === "string" ? agent.wire : "anthropic-messages";
  let url = typeof extra.url === "string" ? extra.url : typeof agent.url === "string" ? agent.url : "";
  let headers: string[] = ["content-type: application/json"];
  if (Array.isArray(extra.headers)) {
    const filtered = extra.headers.filter((item): item is string => typeof item === "string");
    if (filtered.length > 0) headers = filtered;
  }
  let resolvedModel = model;
  let resolvedProvider = provider;
  let resolvedWire = wire;
  let routeMaxTokens: number | undefined = undefined;
  if (model.startsWith("opencode-go/") || model.startsWith("opencode/")) {
    const sessionDir = typeof snapshotOf(ctx).sessionDir === "string"
      ? snapshotOf(ctx).sessionDir as string
      : "";
    const resolved = resolveOpenCodeRoute(model, sessionDir);
    if (resolved !== null) {
      resolvedModel = resolved.route.model;
      resolvedProvider = resolved.provider;
      resolvedWire = resolved.route.wire ?? resolvedWire;
      if (typeof resolved.route.maxTokens === "number" &&
          Number.isFinite(resolved.route.maxTokens) && resolved.route.maxTokens > 0) {
        routeMaxTokens = Math.floor(resolved.route.maxTokens);
      }
      if (typeof resolved.route.contextWindow === "number" &&
          Number.isFinite(resolved.route.contextWindow) && resolved.route.contextWindow > 0) {
        contextWindow = Math.floor(resolved.route.contextWindow);
      }
      if (resolved.missingCredential) {
        url = "";
        headers = [];
      } else {
        url = resolved.url;
        headers = resolved.headers;
      }
    }
  }
  if (url === "") return { kind: "failed", error: "no_model" };
  const transcript = transcriptOf(entries);
  const previous = previousSummary(entries);
  const promptText = SUMMARIZATION_PROMPT +
    (previous !== "" ? "\n\nPrevious summary:\n" + previous : "") +
    "\n\nConversation:\n" + transcript;
  const extraMaxTokens = typeof extra.maxTokens === "number" && Number.isFinite(extra.maxTokens) &&
      extra.maxTokens > 0
    ? Math.floor(extra.maxTokens)
    : undefined;
  const agentMaxTokens = typeof agent.maxOutputTokens === "number" &&
      Number.isFinite(agent.maxOutputTokens) && agent.maxOutputTokens > 0
    ? Math.floor(agent.maxOutputTokens)
    : undefined;
  const baseMaxTokens = extraMaxTokens ?? agentMaxTokens ?? routeMaxTokens ?? DEFAULT_MAX_TOKENS;
  const inputTokens = estimateTokens(SUMMARIZATION_SYSTEM_PROMPT) + estimateTokens(promptText);
  const maxTokens = clampMaxTokensToContext(contextWindow, inputTokens, baseMaxTokens);
  const effort = typeof agent.effort === "string" ? agent.effort : "off";
  const body = renderWireBody({
    wire: resolvedWire,
    model: resolvedModel,
    provider: resolvedProvider,
    effort,
    maxTokens,
    systemText: SUMMARIZATION_SYSTEM_PROMPT,
    tools: [],
    entries: [{
      id: "compact-user",
      kind: "user",
      body: { message: { role: "user", content: promptText } },
    }],
    toolDeltas: [],
    reinject: "",
    cacheBreakpoints: [],
    responseFormat: null,
  });
  const effect = await ctx.effect(
    "llm.stream",
    {
      wire: resolvedWire,
      url,
      headers,
      body,
      model: resolvedModel,
      provider: resolvedProvider,
      cacheRetention: "none",
    },
    { class: "idempotent" },
  );
  if (!effect.ok) return { kind: "failed", error: "compaction_failed" };
  const response = effect.value as Record<string, unknown> | null;
  if (!response || response.ok !== true) {
    const error = response && typeof response.error === "string" ? response.error : "compaction_failed";
    return { kind: "failed", error };
  }
  const blocks = Array.isArray(response.blocks) ? response.blocks : [];
  const summary = blocks
    .filter((block) => block && typeof block === "object" && (block as Record<string, unknown>).type === "text")
    .map((block) => String((block as Record<string, unknown>).text ?? ""))
    .join("")
    .trim();
  if (summary === "") return { kind: "failed", error: "empty_summary" };
  const head = firstKeptEntryId(entries);
  if (head === "") return { kind: "failed", error: "no_context_head" };
  let chars = 0;
  for (const entry of activeEntries(entries)) chars += entryText(entry).length;
  ctx.appendEntry("compaction", {
    summary,
    head,
    tokensBefore: estimateTokens("x".repeat(chars)),
    tokensAfter: estimateTokens(summary),
  });
  return { kind: "done", result: { summaryLength: summary.length, head } };
}

export default defineExtension({
  name: "compaction",
  version: "0.1.0",
  descriptions: { summary: "Context compaction task and policy helpers." },
  tasks: [
    {
      name: "compact",
      version: "0.1.0",
      phases: {
        run: compactRun,
      },
    },
  ],
});
