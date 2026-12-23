// approvals@1.0.0：ask 模式下工具审批 gate（beforeTool wrap + 确定性 key + signal 等待）。
// 只读审批状态来自 session 快照 approvals 文档；等待由 tool 任务转 Waiting 落 signal。

interface DocEnvelope {
  v?: number;
  value?: unknown;
}

function sessionDocs(ctx: StepCtx): Record<string, unknown> {
  const session = (ctx.session ?? {}) as { docs?: Record<string, DocEnvelope | unknown> };
  return session.docs ?? {};
}

function docObject(ctx: StepCtx, name: string): Record<string, unknown> {
  const envelope = sessionDocs(ctx)[name];
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as DocEnvelope).value
      : envelope;
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

function canonicalJson(value: unknown): string {
  if (value === null || typeof value !== "object") return JSON.stringify(value) ?? "null";
  if (Array.isArray(value)) return "[" + value.map((item) => canonicalJson(item)).join(",") + "]";
  const record = value as Record<string, unknown>;
  const keys = Object.keys(record).sort();
  return "{" + keys.map((key) => JSON.stringify(key) + ":" + canonicalJson(record[key])).join(",") + "}";
}

function approvalRequired(mode: string, tool: Record<string, unknown>): boolean {
  if (mode !== "ask") return false;
  if (tool.readOnly === true && tool.requiresApproval !== true) return false;
  return tool.requiresApproval === true || tool.readOnly !== true;
}

async function beforeTool(ctx: StepCtx, payload: unknown, next: () => Promise<unknown> | unknown): Promise<unknown> {
  const meta = docObject(ctx, "meta");
  const mode = typeof meta.approvalMode === "string" ? meta.approvalMode : "auto";
  const record = payload && typeof payload === "object" ? (payload as Record<string, unknown>) : {};
  const name = typeof record.name === "string" ? record.name : "";
  const toolRaw = record.tool && typeof record.tool === "object" ? (record.tool as Record<string, unknown>) : ctx.toolInfo(name) ?? {};
  const tool = toolRaw as Record<string, unknown>;
  if (!approvalRequired(mode, tool)) return await next();
  const args = record.args ?? {};
  const paths = Array.isArray(ctx.toolPaths(name, args)) ? ctx.toolPaths(name, args) : [];
  const digest = ctx.sha256(canonicalJson({ tool: name, args, paths })).slice(0, 32);
  const key = "approval:" + digest;
  const approvals = docObject(ctx, "approvals");
  const entry = approvals[key];
  const decision =
    entry && typeof entry === "object" && typeof (entry as Record<string, unknown>).decision === "string"
      ? ((entry as Record<string, unknown>).decision as string)
      : "";
  if (decision === "allow") return await next();
  if (decision === "deny") return { block: "user denied" };
  return { sleep: { signalKey: key } };
}

export default defineExtension({
  name: "approvals",
  version: "1.0.0",
  descriptions: { summary: "Tool approval gate (ask mode) with deterministic approval keys." },
  signals: [{ name: "approval", version: 1 }],
  wraps: [
    {
      target: "tool",
      hook: "beforeTool",
      run: beforeTool,
    },
  ],
});
