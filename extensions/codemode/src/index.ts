// codemode@1.0.0：在独立 QuickJS 沙箱中编排当前会话的工具。

function asRecord(value: unknown): Record<string, unknown> {
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

function normalizeOutput(raw: unknown): string | ContentBlock[] {
  if (typeof raw === "string") return raw;
  if (raw === undefined || raw === null) return "";
  if (Array.isArray(raw)) {
    if (raw.length > 0 && raw.every((item) => {
      const record = asRecord(item);
      return typeof record.type === "string" && record.type !== "";
    })) {
      return raw as ContentBlock[];
    }
    return JSON.stringify(raw);
  }
  const record = asRecord(raw);
  if (typeof record.type === "string" && record.type !== "" && Object.keys(record).length > 0) {
    return [record as ContentBlock];
  }
  if (typeof raw === "object") return JSON.stringify(raw);
  return String(raw);
}

async function codemodeExecute(rawArgs: unknown, ctx: StepCtx): Promise<ToolResult> {
  const args = asRecord(rawArgs);
  const code = typeof args.code === "string" ? args.code : "";
  if (code.trim() === "") return { output: "codemode failed: code required", isError: true };
  const effectArgs: Record<string, unknown> = { code };
  const timeout = args.timeoutMs;
  if (typeof timeout === "number" && Number.isFinite(timeout) && timeout > 0) {
    effectArgs.timeoutMs = Math.min(600000, Math.floor(timeout));
  }
  // 外层 effect 为 idempotent：崩溃后重入会重跑脚本，由子 key journal 命中已有结果；
  // tool 定义的 replay.class=atMostOnce 用于审批/安全语义。
  const effect = await ctx.effect("codemode.exec", effectArgs, { class: "idempotent" });
  if (!effect.ok) return { output: `codemode failed: ${effect.error}`, isError: true };
  const value = asRecord(effect.value);
  if (value.store && typeof value.store === "object" && !Array.isArray(value.store)) {
    ctx.setDoc("x.codemode.store", 1, value.store);
  }
  const calls = Array.isArray(value.calls) ? value.calls : [];
  const logs = Array.isArray(value.logs)
    ? value.logs.filter((item): item is string => typeof item === "string")
    : [];
  const details: Record<string, unknown> = { calls };
  if (logs.length > 0) details.logs = logs;
  return { output: normalizeOutput(value.output), details };
}

export default defineExtension({
  name: "codemode",
  version: "1.0.0",
  descriptions: { summary: "Sandboxed JS orchestration of session tools with child effect journal." },
  tools: [
    {
      name: "codemode",
      description: "Write and run a JS script that orchestrates the session's other tools.",
      parameters: {
        type: "object",
        properties: {
          code: { type: "string" },
          timeoutMs: { type: "integer" },
        },
        required: ["code"],
      },
      replay: { class: "atMostOnce" },
      requires: [],
      readOnly: false,
      requiresApproval: true,
      execute: codemodeExecute,
    },
  ],
});
