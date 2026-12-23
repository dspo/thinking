// spill@1.0.0：超长工具输出落盘 + spill_read 读取片段。

export const DEFAULT_SPILL_MAX_INLINE_CHARS = 30000;

interface DocEnvelope {
  value?: unknown;
}

function asRecord(value: unknown): Record<string, unknown> {
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

function docObject(ctx: StepCtx, name: string): Record<string, unknown> {
  const session = (ctx.session ?? {}) as { docs?: Record<string, DocEnvelope | unknown> };
  const envelope = session.docs?.[name];
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as DocEnvelope).value
      : envelope;
  return asRecord(value);
}

function sessionDirOf(ctx: StepCtx): string {
  const session = ctx.session as { sessionDir?: unknown } | undefined;
  return typeof session?.sessionDir === "string" ? session.sessionDir : "";
}

export function spillMaxInlineChars(ctx: StepCtx): number {
  const agent = docObject(ctx, "agent");
  if (typeof agent.spillMaxInlineChars === "number" &&
      Number.isFinite(agent.spillMaxInlineChars) &&
      agent.spillMaxInlineChars > 0) {
    return Math.floor(agent.spillMaxInlineChars);
  }
  const config = docObject(ctx, "x.spill");
  if (typeof config.maxInlineChars === "number" &&
      Number.isFinite(config.maxInlineChars) &&
      config.maxInlineChars > 0) {
    return Math.floor(config.maxInlineChars);
  }
  return DEFAULT_SPILL_MAX_INLINE_CHARS;
}

function mergeDetails(details: unknown, patch: Record<string, unknown>): Record<string, unknown> {
  if (details && typeof details === "object" && !Array.isArray(details)) {
    return { ...(details as Record<string, unknown>), ...patch };
  }
  if (details === undefined || details === null) return { ...patch };
  return { originalDetails: details, ...patch };
}

async function afterTool(
  ctx: StepCtx,
  payload: unknown,
  next: () => Promise<unknown> | unknown,
): Promise<unknown> {
  const original = await next();
  const payloadRecord = asRecord(payload);
  if (payloadRecord.name === "spill_read") return original;
  const record = asRecord(original);
  const output = record.output;
  if (typeof output !== "string") return original;
  const maxInline = spillMaxInlineChars(ctx);
  if (output.length <= maxInline) return original;
  const sessionDir = sessionDirOf(ctx);
  if (sessionDir === "") return original;
  const id = ctx.sha256(output).slice(0, 16);
  const artifactPath = `${sessionDir}/artifacts/${id}.txt`;
  const written = await ctx.effect(
    "fs.write",
    { path: artifactPath, content: output },
    { class: "idempotent" },
  );
  if (!written.ok) {
    return {
      ...record,
      details: mergeDetails(record.details, { spillFailed: true }),
    };
  }
  const locator = `\n[output spilled to artifact ${id}; use spill_read(id, offset, limit)]`;
  return {
    ...record,
    output: output.slice(0, maxInline) + locator,
    details: mergeDetails(record.details, { spillId: id, spillChars: output.length }),
  };
}

function numberArg(args: Record<string, unknown>, key: string, fallback: number): number {
  const value = args[key];
  if (typeof value === "number" && Number.isFinite(value) && value >= 0) {
    return Math.floor(value);
  }
  return fallback;
}

async function spillReadExecute(rawArgs: unknown, ctx: StepCtx): Promise<ToolResult> {
  const args = asRecord(rawArgs);
  const id = typeof args.id === "string" ? args.id : "";
  if (!/^[0-9a-f]{16}$/.test(id)) {
    return { output: "spill_read failed: invalid artifact id", isError: true };
  }
  const sessionDir = sessionDirOf(ctx);
  if (sessionDir === "") {
    return { output: "spill_read failed: session directory unavailable", isError: true };
  }
  const offset = numberArg(args, "offset", 0);
  const limit = numberArg(args, "limit", 0);
  const effect = await ctx.effect(
    "fs.read",
    { path: `${sessionDir}/artifacts/${id}.txt`, offset, limit },
    { class: "pure" },
  );
  if (!effect.ok) {
    return { output: `spill_read failed: ${effect.error}`, isError: true };
  }
  const content = asRecord(effect.value).content;
  return {
    output: typeof content === "string" ? content : "",
    details: { id, offset, limit },
  };
}

export default defineExtension({
  name: "spill",
  version: "1.0.0",
  descriptions: { summary: "Spill oversized tool outputs to session artifacts and read snippets." },
  wraps: [
    {
      target: "tool",
      hook: "afterTool",
      run: afterTool,
    },
  ],
  tools: [
    {
      name: "spill_read",
      description: "Retrieve the full text of a tool output that was spilled out of context.",
      parameters: {
        type: "object",
        properties: {
          id: { type: "string" },
          offset: { type: "integer" },
          limit: { type: "integer" },
        },
        required: ["id"],
      },
      replay: { class: "pure" },
      requires: ["fs.read"],
      readOnly: true,
      execute: spillReadExecute,
    },
  ],
});
