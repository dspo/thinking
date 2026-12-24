// tool@0.1.0：单工具调用任务（beforeTool wraps → execute → afterTool → tool_result entry）。
// 审批等待：wrap 返回 {sleep:{signalKey}} → live.pendingGate + Waiting(signal:<key>)，唤醒后从头重跑。

interface DocEnvelope {
  v?: number;
  value?: unknown;
}

interface ToolCallCheckpoint {
  callId?: string;
  name?: string;
  args?: unknown;
}

function docsOf(ctx: StepCtx): Record<string, DocEnvelope | unknown> {
  const session = (ctx.session ?? {}) as { docs?: Record<string, DocEnvelope | unknown> };
  return session.docs ?? {};
}

function docObject(ctx: StepCtx, name: string): Record<string, unknown> {
  const envelope = docsOf(ctx)[name];
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as DocEnvelope).value
      : envelope;
  return value && typeof value === "object" && !Array.isArray(value)
    ? { ...(value as Record<string, unknown>) }
    : {};
}

function liveWithTool(
  live: Record<string, unknown>,
  callId: string,
  name: string,
  status: string,
  waitingOn?: string[],
): Record<string, unknown> {
  const existing = Array.isArray(live.tools) ? (live.tools as unknown[]) : [];
  const nextTools: Record<string, unknown>[] = [];
  let replaced = false;
  for (const item of existing) {
    if (!item || typeof item !== "object") continue;
    const record = item as Record<string, unknown>;
    if (record.callId === callId) {
      const updated: Record<string, unknown> = { ...record, name, status };
      if (waitingOn !== undefined) updated.waitingOn = waitingOn;
      else delete updated.waitingOn;
      nextTools.push(updated);
      replaced = true;
    } else {
      nextTools.push({ ...record });
    }
  }
  if (!replaced) {
    const entry: Record<string, unknown> = { callId, name, status };
    if (waitingOn !== undefined) entry.waitingOn = waitingOn;
    nextTools.push(entry);
  }
  return { ...live, tools: nextTools };
}

function toToolResult(raw: unknown): ToolResult {
  if (raw && typeof raw === "object") {
    const record = raw as Record<string, unknown>;
    const output = record.output;
    const outputValue: string | ContentBlock[] =
      typeof output === "string" || Array.isArray(output)
        ? (output as string | ContentBlock[])
        : output === undefined || output === null
          ? ""
          : typeof output === "object"
            ? JSON.stringify(output)
            : String(output);
    const result: ToolResult = { output: outputValue, isError: record.isError === true };
    if (record.details !== undefined) result.details = record.details;
    if (record.structuredContent !== undefined) {
      result.structuredContent = record.structuredContent;
    }
    return result;
  }
  return { output: raw === undefined || raw === null ? "" : String(raw), isError: false };
}

async function runTool(ctx: StepCtx): Promise<Outcome> {
  const checkpoint = (ctx.checkpoint && typeof ctx.checkpoint === "object"
    ? ctx.checkpoint
    : {}) as ToolCallCheckpoint;
  const callId = typeof checkpoint.callId === "string" ? checkpoint.callId : "";
  const name = typeof checkpoint.name === "string" ? checkpoint.name : "";
  const args = checkpoint.args ?? {};
  if (callId === "" || name === "") {
    return { kind: "failed", error: "invalid_tool_checkpoint" };
  }
  const originalCheckpoint = { callId, name, args };
  const info = ctx.toolInfo(name);
  const infoRecord = info && typeof info === "object" ? (info as unknown as Record<string, unknown>) : {};
  let live = docObject(ctx, "live");
  if (live.pendingGate && typeof live.pendingGate === "object") {
    const gate = live.pendingGate as Record<string, unknown>;
    if (gate.taskId === ctx.taskId) {
      const copy: Record<string, unknown> = { ...live };
      delete copy.pendingGate;
      live = copy;
    }
  }
  live = liveWithTool(live, callId, name, "running");

  const payload = { taskId: ctx.taskId, callId, name, args, tool: infoRecord };
  const stepResult = await ctx.runWraps("tool", "beforeTool", payload, async () => {
    return await ctx.callTool(name, args);
  });

  if (stepResult && typeof stepResult === "object") {
    const record = stepResult as Record<string, unknown>;
    const sleep = record.sleep;
    if (sleep && typeof sleep === "object") {
      const signalKey = (sleep as Record<string, unknown>).signalKey;
      if (typeof signalKey === "string" && signalKey !== "") {
        const gate = { taskId: ctx.taskId, tool: name, args, key: signalKey };
        const nextLive = liveWithTool(live, callId, name, "waiting", ["signal:" + signalKey]);
        nextLive.pendingGate = gate;
        ctx.setDoc("live", 1, nextLive);
        return {
          kind: "waiting",
          waitingOn: ["signal:" + signalKey],
          checkpoint: originalCheckpoint,
        };
      }
    }
    const defer = record.defer;
    if (defer && typeof defer === "object") {
      const deferRecord = defer as Record<string, unknown>;
      const rawWaiting = deferRecord.waitingOn;
      if (Array.isArray(rawWaiting)) {
        const waitingOn = rawWaiting.filter(
          (item): item is string => typeof item === "string" && item !== "",
        );
        if (waitingOn.length > 0) {
          const baseCheckpoint =
            ctx.checkpoint && typeof ctx.checkpoint === "object"
              ? { ...(ctx.checkpoint as Record<string, unknown>) }
              : { ...originalCheckpoint };
          const extra =
            deferRecord.checkpoint && typeof deferRecord.checkpoint === "object"
              ? (deferRecord.checkpoint as Record<string, unknown>)
              : {};
          const mergedCheckpoint = { ...baseCheckpoint, ...extra };
          let nextLive = liveWithTool(live, callId, name, "waiting", waitingOn);
          if (nextLive.pendingGate && typeof nextLive.pendingGate === "object") {
            const gate = nextLive.pendingGate as Record<string, unknown>;
            if (gate.taskId === ctx.taskId) {
              const copy: Record<string, unknown> = { ...nextLive };
              delete copy.pendingGate;
              nextLive = copy;
            }
          }
          ctx.setDoc("live", 1, nextLive);
          return { kind: "waiting", waitingOn, checkpoint: mergedCheckpoint };
        }
      }
    }
  }

  let result: ToolResult;
  if (stepResult && typeof stepResult === "object") {
    const record = stepResult as Record<string, unknown>;
    if (typeof record.block === "string" || record.block === true) {
      result = {
        output: typeof record.block === "string" && record.block !== "" ? record.block : "blocked",
        isError: true,
      };
    } else if (typeof record.rewriteArgs === "object" && record.rewriteArgs !== null) {
      result = toToolResult(await ctx.callTool(name, record.rewriteArgs));
    } else if ("output" in record || "isError" in record) {
      result = toToolResult(record);
    } else {
      result = toToolResult(await ctx.callTool(name, args));
    }
  } else if (stepResult === undefined) {
    result = toToolResult(await ctx.callTool(name, args));
  } else {
    result = toToolResult(stepResult);
  }

  const after = await ctx.runWraps(
    "tool",
    "afterTool",
    { ...payload, result },
    async () => result,
  );
  if (after !== undefined) result = toToolResult(after);

  const isError = result.isError === true;
  const entryBody: Record<string, unknown> = {
    toolUseId: callId,
    name,
    content: result.output,
    isError,
  };
  if (result.details !== undefined) entryBody.details = result.details;
  if (result.structuredContent !== undefined) {
    entryBody.structuredContent = result.structuredContent;
  }
  ctx.appendEntry("tool_result", entryBody);
  live = liveWithTool(live, callId, name, isError ? "error" : "done");
  if (live.pendingGate && typeof live.pendingGate === "object") {
    const gate = live.pendingGate as Record<string, unknown>;
    if (gate.taskId === ctx.taskId) {
      const copy: Record<string, unknown> = { ...live };
      delete copy.pendingGate;
      live = copy;
    }
  }
  ctx.setDoc("live", 1, live);
  const resultRecord: Record<string, unknown> = {
    callId,
    name,
    content: result.output,
    isError,
  };
  if (result.details !== undefined) resultRecord.details = result.details;
  if (result.structuredContent !== undefined) {
    resultRecord.structuredContent = result.structuredContent;
  }
  return {
    kind: "done",
    result: resultRecord,
  };
}

export default defineExtension({
  name: "tool",
  version: "0.1.0",
  descriptions: { summary: "Single tool invocation task with wrap chain and approval waits." },
  tasks: [
    {
      name: "tool",
      version: "0.1.0",
      phases: {
        run: runTool,
      },
    },
  ],
});
