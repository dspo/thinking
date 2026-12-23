// reminders 纯状态机（extensions.md §2.8）：所有状态可从提交的 entries + live.reminders 重建。
export const BUDGET_REMINDER_LINES = [0.5, 0.25, 0.1];
export const MAX_WARNINGS_PER_TURN = 3;
export const DOOM_WARN_THRESHOLD = 3;

export interface ReminderInputEntry {
  id?: string;
  kind?: string;
  body?: Record<string, unknown>;
  seq?: number;
}

export interface ReminderState {
  budgetTriggered: number[];
  doomStreaks: Record<string, number>;
  doomWarned: Record<string, boolean>;
  lastBatchSignatures: string[];
  lastRealUserId: string;
  lastCompactionId: string;
  processedAssistants: number;
  warningsThisTurn: number;
  turnKey: string;
}

export interface ReminderOutput {
  kind: "budget" | "doom";
  text: string;
}

export interface ReminderEvent {
  type: "doom_loop";
  payload: Record<string, unknown>;
}

export interface ReminderEvaluation {
  state: ReminderState;
  reminders: ReminderOutput[];
  events: ReminderEvent[];
}

export function initialReminderState(): ReminderState {
  return {
    budgetTriggered: [],
    doomStreaks: {},
    doomWarned: {},
    lastBatchSignatures: [],
    lastRealUserId: "",
    lastCompactionId: "",
    processedAssistants: 0,
    warningsThisTurn: 0,
    turnKey: "",
  };
}

export function stableJson(value: unknown): string {
  if (value === null || typeof value !== "object") return JSON.stringify(value) ?? "null";
  if (Array.isArray(value)) return "[" + value.map((item) => stableJson(item)).join(",") + "]";
  const record = value as Record<string, unknown>;
  const keys = Object.keys(record).filter((key) => record[key] !== undefined).sort();
  return "{" + keys.map((key) => JSON.stringify(key) + ":" + stableJson(record[key])).join(",") + "}";
}

export function buildBudgetReminder(remaining: number, window: number): string {
  const pct = window > 0 ? Math.max(0, Math.round((remaining / window) * 100)) : 0;
  return `<harness type="budget">Context budget: approximately ${remaining} tokens remaining (${pct}% of window). Wrap up: deliver your conclusions from what you have; avoid starting broad new investigation.</harness>`;
}

export function buildDoomReminder(tool: string, streak: number): string {
  return `<harness type="doom">You have called ${tool} with the same input ${streak} times in a row. Use the existing result to take a different next step, explain the blocker, or ask the user for guidance.</harness>`;
}

function realUserText(body: Record<string, unknown>): string | null {
  const message = body.message;
  if (!message || typeof message !== "object") return null;
  const content = (message as Record<string, unknown>).content;
  let text = "";
  if (typeof content === "string") text = content;
  else if (Array.isArray(content)) {
    for (const raw of content) {
      if (raw && typeof raw === "object") {
        const block = raw as Record<string, unknown>;
        if (block.type === "text" && typeof block.text === "string") text += block.text;
      }
    }
  }
  if (text.startsWith("<todo-list>") || text.startsWith("<runtime-context>") || text.startsWith("<harness type=")) {
    return null;
  }
  return text;
}

function toolUseBlocks(entry: ReminderInputEntry): { signature: string; tool: string }[] {
  if (entry.kind !== "assistant") return [];
  const message = entry.body?.message;
  if (!message || typeof message !== "object") return [];
  const content = (message as Record<string, unknown>).content;
  if (!Array.isArray(content)) return [];
  const out: { signature: string; tool: string }[] = [];
  const seen = new Set<string>();
  for (const raw of content) {
    if (!raw || typeof raw !== "object") continue;
    const block = raw as Record<string, unknown>;
    if (block.type !== "tool_use" || typeof block.name !== "string") continue;
    const signature = block.name + ":" + stableJson(block.input ?? {});
    if (seen.has(signature)) continue;
    seen.add(signature);
    out.push({ signature, tool: block.name });
  }
  return out;
}

export function evaluateReminders(
  previous: ReminderState,
  entries: ReminderInputEntry[],
  context: { window: number; estimateTokens: number; maxTurns?: number },
): ReminderEvaluation {
  const state: ReminderState = {
    ...initialReminderState(),
    ...previous,
    budgetTriggered: [...previous.budgetTriggered],
    doomStreaks: { ...previous.doomStreaks },
    doomWarned: { ...previous.doomWarned },
    lastBatchSignatures: [...previous.lastBatchSignatures],
  };
  const reminders: ReminderOutput[] = [];
  const events: ReminderEvent[] = [];

  // 最新 compaction re-arm。
  let latestCompactionId = "";
  for (let i = entries.length - 1; i >= 0; i -= 1) {
    if (entries[i].kind === "compaction") {
      latestCompactionId = entries[i].id ?? "";
      break;
    }
  }
  if (latestCompactionId !== "" && latestCompactionId !== state.lastCompactionId) {
    state.lastCompactionId = latestCompactionId;
    state.budgetTriggered = [];
  }

  // 真实用户输入 re-anchor（清 budgetTriggered 与 doom streak/warned）。
  let lastRealUser: ReminderInputEntry | null = null;
  let realUserCount = 0;
  for (let i = 0; i < entries.length; i += 1) {
    if (entries[i].kind !== "user") continue;
    if (realUserText(entries[i].body ?? {}) === null) continue;
    realUserCount += 1;
    lastRealUser = entries[i];
  }
  const lastRealText = lastRealUser ? realUserText(lastRealUser.body ?? {}) ?? "" : "";
  const lastRealUserId = lastRealUser ? `${realUserCount}:${lastRealText}` : "";
  if (lastRealUserId !== "" && lastRealUserId !== state.lastRealUserId) {
    state.lastRealUserId = lastRealUserId;
    state.budgetTriggered = [];
    state.doomStreaks = {};
    state.doomWarned = {};
    state.lastBatchSignatures = [];
    state.warningsThisTurn = 0;
    state.turnKey = lastRealUserId;
  }
  if (lastRealUserId !== "" && state.turnKey !== lastRealUserId) {
    state.turnKey = lastRealUserId;
    state.warningsThisTurn = 0;
  }

  const allowedByTurn = (): boolean => state.warningsThisTurn < MAX_WARNINGS_PER_TURN;
  const existingReminderTexts = new Set<string>();
  for (const entry of entries) {
    if (entry.kind !== "custom") continue;
    if (entry.body?.customType !== "thinking.reminder") continue;
    const data = entry.body.data;
    if (data && typeof data === "object" && typeof (data as Record<string, unknown>).text === "string") {
      existingReminderTexts.add((data as Record<string, unknown>).text as string);
    }
  }

  // 处理新的 assistant 批（doom 连续签名）。
  const assistants = entries.filter((entry) => entry.kind === "assistant");
  const start = Math.min(state.processedAssistants, assistants.length);
  for (let index = start; index < assistants.length; index += 1) {
    const blocks = toolUseBlocks(assistants[index]);
    const nextStreaks: Record<string, number> = {};
    const nextWarned: Record<string, boolean> = {};
    if (blocks.length === 0) {
      // 空批/无工具 assistant：清零所有 streak（episode 结束）。
      state.doomStreaks = {};
      state.doomWarned = {};
      state.lastBatchSignatures = [];
      continue;
    }
    const batchSignatures = blocks.map((block) => block.signature);
    for (const block of blocks) {
      const previousStreak = state.lastBatchSignatures.includes(block.signature)
        ? state.doomStreaks[block.signature] ?? 0
        : 0;
      const streak = previousStreak + 1;
      nextStreaks[block.signature] = streak;
      const wasWarned = state.lastBatchSignatures.includes(block.signature)
        ? state.doomWarned[block.signature] === true
        : false;
      nextWarned[block.signature] = wasWarned;
      if (streak >= DOOM_WARN_THRESHOLD && !wasWarned) {
        nextWarned[block.signature] = true;
        events.push({
          type: "doom_loop",
          payload: { signature: block.signature, streak, tool: block.tool },
        });
        if (allowedByTurn()) {
          const text = buildDoomReminder(block.tool, streak);
          if (!existingReminderTexts.has(text) && !reminders.some((item) => item.text === text)) {
            reminders.push({ kind: "doom", text });
            state.warningsThisTurn += 1;
          }
        }
      }
    }
    // 断档签名：从 streak/warned 中清除（新 episode 可重新 warn）。
    state.doomStreaks = nextStreaks;
    state.doomWarned = nextWarned;
    state.lastBatchSignatures = batchSignatures;
  }
  state.processedAssistants = assistants.length;

  // 预算线（最深未触发且已跌破；一次观测最多一条）。
  if (context.window > 0 && allowedByTurn()) {
    const remaining = Math.max(0, context.window - context.estimateTokens);
    const fraction = remaining / context.window;
    let chosen: number | null = null;
    for (const line of BUDGET_REMINDER_LINES) {
      const marker = Math.round(line * 100);
      if (fraction <= line && !state.budgetTriggered.includes(marker)) {
        chosen = marker;
      }
    }
    if (chosen !== null) {
      const text = buildBudgetReminder(remaining, context.window);
      state.budgetTriggered.push(chosen);
      if (!existingReminderTexts.has(text) && !reminders.some((item) => item.text === text)) {
        reminders.push({ kind: "budget", text });
        state.warningsThisTurn += 1;
      }
    }
  }

  // 同字节去重（已存在同一提醒文本则不再排队；状态仍推进避免重复观测）。
  void context.maxTurns;
  return { state, reminders, events };
}
