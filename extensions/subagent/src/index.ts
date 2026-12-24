// subagent@1.0.0：dispatch 工具创建 subagent 任务；任务创建并等待子会话。

interface SpawnResult {
  sessionId: string;
  taskId: string;
  background: boolean;
}

function asRecord(value: unknown): Record<string, unknown> {
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

function parseMode(raw: unknown): "fresh" | "history_seeded" | "background" | null {
  if (raw === undefined || raw === null) return "fresh";
  if (raw === "fresh" || raw === "history_seeded" || raw === "background") return raw;
  return null;
}

function nextTaskId(ctx: StepCtx): string {
  const session = asRecord(ctx.session);
  const liveSeq = typeof ctx.currentSeq === "function" ? Number(ctx.currentSeq()) : NaN;
  const seq = Number.isFinite(liveSeq) && liveSeq >= 0
    ? Math.floor(liveSeq) + 1
    : typeof session.seq === "number"
      ? Math.floor(session.seq) + 1
      : 1;
  const tasks = asRecord(session.tasks);
  let index = 0;
  while (Object.prototype.hasOwnProperty.call(tasks, `t-${seq}-${index}`)) index += 1;
  return `t-${seq}-${index}`;
}

function explainChildSessionId(ctx: StepCtx, taskId: string, task: string): string {
  const hex = ctx.sha256(`${ctx.sessionId}:${taskId}:${task}`).slice(0, 32);
  return `${hex.slice(0, 8)}-${hex.slice(8, 12)}-7${hex.slice(13, 16)}-${hex.slice(16, 20)}-${hex.slice(20, 32)}`;
}

async function spawnChild(
  ctx: StepCtx,
  task: string,
  mode: string,
  name?: string,
): Promise<{ ok: true; spawn: SpawnResult } | { ok: false; error: string }> {
  const args: Record<string, unknown> = { task, mode };
  if (name !== undefined && name !== "") args.name = name;
  const effect = await ctx.effect("subagent.spawn", args, { class: "idempotent" });
  if (!effect.ok) return { ok: false, error: effect.error };
  const value = asRecord(effect.value);
  const sessionId = typeof value.sessionId === "string" ? value.sessionId : "";
  const taskId = typeof value.taskId === "string" ? value.taskId : "";
  if (sessionId === "") return { ok: false, error: "subagent spawn missing sessionId" };
  return {
    ok: true,
    spawn: { sessionId, taskId, background: value.background === true },
  };
}

function rememberChildSession(ctx: StepCtx, callId: string, childSessionId: string): void {
  if (callId === "") return;
  const session = asRecord(ctx.session);
  const docs = asRecord(session.docs);
  const rawLive = asRecord(docs.live);
  const live = rawLive.value !== undefined ? asRecord(rawLive.value) : rawLive;
  const existing = Array.isArray(live.tools) ? (live.tools as unknown[]) : [];
  let matched = false;
  const tools = existing.map((item) => {
    const record = asRecord(item);
    if (record.callId === callId) {
      matched = true;
      return { ...record, childSession: childSessionId };
    }
    return item;
  });
  if (!matched) {
    tools.push({ callId, name: "dispatch", status: "waiting", childSession: childSessionId });
  }
  ctx.setDoc("live", 1, { ...live, tools });
}

async function dispatchExecute(rawArgs: unknown, ctx: StepCtx): Promise<ToolResult> {
  const args = asRecord(rawArgs);
  const task = typeof args.task === "string" ? args.task : "";
  if (task.trim() === "") return { output: "dispatch failed: task required", isError: true };
  const mode = parseMode(args.mode);
  if (mode === null) {
    return {
      output: "dispatch failed: mode must be fresh|history_seeded|background",
      isError: true,
    };
  }
  const name = typeof args.name === "string" ? args.name : "";
  const checkpoint = asRecord(ctx.checkpoint);
  const existing = asRecord(checkpoint.subagent);
  const existingTaskId = typeof existing.taskId === "string" ? existing.taskId : "";
  if (existingTaskId !== "") {
    const session = asRecord(ctx.session);
    const tasks = asRecord(session.tasks);
    const taskRecord = asRecord(tasks[existingTaskId]);
    const status = typeof taskRecord.status === "string" ? taskRecord.status : "";
    if (status === "done") {
      const result = asRecord(taskRecord.result);
      const text = typeof result.text === "string" ? result.text : "";
      const ok = result.ok === true;
      const childSession =
        typeof result.sessionId === "string"
          ? result.sessionId
          : typeof existing.childSessionId === "string"
            ? existing.childSessionId
            : "";
      return {
        output: ok ? text : text === "" ? "subagent failed" : text,
        isError: !ok,
        details: { sessionId: childSession, taskId: existingTaskId, ok },
      };
    }
    if (status === "failed") {
      const error = typeof taskRecord.error === "string" ? taskRecord.error : "subagent failed";
      return { output: error, isError: true, details: { taskId: existingTaskId, ok: false } };
    }
    return {
      output: "",
      defer: {
        waitingOn: ["task:" + existingTaskId],
        checkpoint: { subagent: { ...existing, taskId: existingTaskId } },
      },
    };
  }

  const subagentTaskId = nextTaskId(ctx);
  const childSessionId = explainChildSessionId(ctx, subagentTaskId, task);
  const callId = typeof checkpoint.callId === "string" ? checkpoint.callId : "";
  const owner = mode === "background" ? null : ctx.taskId;
  ctx.draftOp({
    op: "task",
    type: "create",
    id: subagentTaskId,
    name: "subagent",
    version: "1.0.0",
    phase: "run",
    owner,
    checkpoint: { task, mode, name, callId },
  });
  if (mode === "background") {
    return {
      output: JSON.stringify({
        background: true,
        sessionId: childSessionId,
        taskId: subagentTaskId,
      }),
      details: {
        sessionId: childSessionId,
        taskId: subagentTaskId,
        background: true,
      },
    };
  }
  return {
    output: "",
    defer: {
      waitingOn: ["task:" + subagentTaskId],
      checkpoint: { subagent: { taskId: subagentTaskId, childSessionId } },
    },
  };
}

async function subagentRun(ctx: StepCtx): Promise<Outcome> {
  const checkpoint = asRecord(ctx.checkpoint);
  const task = typeof checkpoint.task === "string" ? checkpoint.task : "";
  if (task.trim() === "") return { kind: "failed", error: "subagent task prompt required" };
  const mode = parseMode(checkpoint.mode) ?? "fresh";
  const name = typeof checkpoint.name === "string" ? checkpoint.name : undefined;
  const spawned = await spawnChild(ctx, task, mode, name);
  if (!spawned.ok) return { kind: "failed", error: spawned.error };
  const child = spawned.spawn;
  const dispatched = checkpoint.dispatched === true || typeof checkpoint.childSessionId === "string";
  if (!dispatched) {
    const callId = typeof checkpoint.callId === "string" ? checkpoint.callId : "";
    rememberChildSession(ctx, callId, child.sessionId);
    return {
      kind: "waiting",
      waitingOn: ["session:" + child.sessionId],
      checkpoint: {
        ...checkpoint,
        childSessionId: child.sessionId,
        childTaskId: child.taskId,
        dispatched: true,
      },
    };
  }
  const read = await ctx.effect(
    "subagent.read",
    { sessionId: child.sessionId },
    { class: "pure" },
  );
  if (!read.ok) return { kind: "failed", error: `subagent read failed: ${read.error}` };
  const result = asRecord(read.value);
  if (result.terminal !== true) {
    return {
      kind: "waiting",
      waitingOn: ["session:" + child.sessionId],
      checkpoint: {
        ...checkpoint,
        childSessionId: child.sessionId,
        childTaskId: child.taskId,
        dispatched: true,
      },
    };
  }
  return {
    kind: "done",
    result: {
      sessionId: child.sessionId,
      taskId: child.taskId,
      ok: result.ok === true,
      text: typeof result.text === "string" ? result.text : "",
    },
  };
}

export default defineExtension({
  name: "subagent",
  version: "1.0.0",
  descriptions: { summary: "Subagent dispatch tool and subagent task." },
  tasks: [
    {
      name: "subagent",
      version: "1.0.0",
      phases: { run: subagentRun },
    },
  ],
  tools: [
    {
      name: "dispatch",
      description: "Dispatch a subagent task in a fresh or history-seeded child session.",
      parameters: {
        type: "object",
        properties: {
          task: { type: "string" },
          mode: { type: "string", enum: ["fresh", "history_seeded", "background"] },
          name: { type: "string" },
        },
        required: ["task"],
      },
      replay: { class: "idempotent" },
      requires: [],
      readOnly: true,
      execute: dispatchExecute,
    },
  ],
});
