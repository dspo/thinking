// tokenmeter/usage：ceil(len/4) 估算与 usage 文档累加。

export function estimateTokens(text: string): number {
  if (text === "") return 0;
  return Math.ceil(text.length / 4);
}

function contentText(content: unknown): string {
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

export function estimateEntryTokens(entry: unknown): number {
  if (!entry || typeof entry !== "object") return 0;
  const record = entry as Record<string, unknown>;
  const kind = typeof record.kind === "string" ? record.kind : "";
  const body = record.body && typeof record.body === "object"
    ? (record.body as Record<string, unknown>)
    : {};
  if (kind === "user" || kind === "assistant") {
    const message = body.message && typeof body.message === "object"
      ? (body.message as Record<string, unknown>)
      : {};
    return estimateTokens(contentText(message.content));
  }
  if (kind === "tool_result") return estimateTokens(contentText(body.content));
  if (kind === "custom") {
    if (body.customType === "thinking.reminder") {
      const data = body.data && typeof body.data === "object"
        ? (body.data as Record<string, unknown>)
        : {};
      return typeof data.text === "string" ? estimateTokens(data.text) : 0;
    }
    return 0;
  }
  if (kind === "compaction") {
    return typeof body.summary === "string" ? estimateTokens(body.summary) : 0;
  }
  return 0;
}

function finiteNumber(value: unknown): number {
  return typeof value === "number" && Number.isFinite(value) ? value : 0;
}

export function accumulateUsage(
  previous: unknown,
  delta: unknown,
  nowMs: number,
): Record<string, unknown> {
  const prev = previous && typeof previous === "object"
    ? (previous as Record<string, unknown>)
    : {};
  const next = delta && typeof delta === "object" ? (delta as Record<string, unknown>) : {};
  const costPrevious = typeof prev.costMicros === "number" && Number.isFinite(prev.costMicros)
    ? prev.costMicros
    : 0;
  const costDelta = typeof next.costMicros === "number" && Number.isFinite(next.costMicros)
    ? next.costMicros
    : 0;
  const out: Record<string, unknown> = {
    input: finiteNumber(prev.input) + finiteNumber(next.input),
    output: finiteNumber(prev.output) + finiteNumber(next.output),
    cacheRead: finiteNumber(prev.cacheRead) + finiteNumber(next.cacheRead),
    cacheWrite: finiteNumber(prev.cacheWrite) + finiteNumber(next.cacheWrite),
    updatedAt: nowMs,
  };
  if (costPrevious !== 0 || costDelta !== 0) out.costMicros = costPrevious + costDelta;
  return out;
}
