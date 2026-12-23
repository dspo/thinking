// 检查面板：任务图/文档/prompt recipe 摘要与事件计数（Tab 或 /inspect）。
import { Box, Text, useInput } from "ink";
import { useState } from "react";
import type { TuiState } from "../store.ts";

export interface InspectPanelProps {
  state: TuiState;
  isActive: boolean;
  onClose: () => void;
  onOpenSubagent?: (sessionId: string) => void;
}

function asRecord(value: unknown): Record<string, unknown> | null {
  return typeof value === "object" && value !== null && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : null;
}

function shortJson(value: unknown, max = 140): string {
  let text: string;
  try {
    text = typeof value === "string" ? value : JSON.stringify(value) ?? String(value);
  } catch {
    text = String(value);
  }
  return text.length > max ? `${text.slice(0, max)}…` : text;
}

function docSummary(name: string, value: unknown): string {
  if (name === "live") {
    const live = asRecord(value);
    if (live !== null) {
      const status = typeof live.status === "string" ? live.status : "?";
      const gate = asRecord(live.pendingGate);
      return `status=${status}${gate !== null ? ` pendingGate=${String(gate.key ?? "")}` : ""}`;
    }
  }
  if (name === "inbox" && Array.isArray(value)) {
    const queued = value.filter((item) => asRecord(item)?.state === "queued").length;
    return `${value.length} items (${queued} queued)`;
  }
  if (name === "approvals") {
    const approvals = asRecord(value);
    if (approvals !== null) return `${Object.keys(approvals).length} decisions`;
  }
  if (name === "prompt") {
    const prompt = asRecord(value);
    if (prompt !== null) {
      const sections = Array.isArray(prompt.sections) ? prompt.sections.length : 0;
      const tools = Array.isArray(prompt.tools) ? prompt.tools.length : 0;
      const missing = Array.isArray(prompt.missing) ? prompt.missing.length : 0;
      return `recipeId=${String(prompt.recipeId ?? "")} sections=${sections} tools=${tools} missing=${missing}`;
    }
  }
  if (name === "textfile") {
    const textfile = asRecord(value);
    if (textfile !== null) {
      return `${Object.keys(textfile).length} files: ${Object.keys(textfile).join(", ")}`;
    }
  }
  return shortJson(value);
}

function recipeView(state: TuiState): string[] {
  const lines: string[] = [];
  const doc = asRecord(state.docs.prompt);
  if (doc !== null) {
    lines.push(`recipeId ${String(doc.recipeId ?? "")}`);
    if (Array.isArray(doc.sections)) {
      for (const raw of doc.sections) {
        const section = asRecord(raw);
        if (section === null) continue;
        lines.push(
          `  section ${String(section.name ?? "")} hash=${String(section.hash ?? "").slice(0, 12)} origin=${String(section.origin ?? "")}`,
        );
      }
    }
    if (Array.isArray(doc.tools)) {
      for (const raw of doc.tools) {
        const tool = asRecord(raw);
        if (tool === null) continue;
        lines.push(
          `  tool ${String(tool.name ?? "")} hash=${String(tool.hash ?? "").slice(0, 12)} origin=${String(tool.origin ?? "")}`,
        );
      }
    }
    if (Array.isArray(doc.missing) && doc.missing.length > 0) {
      lines.push(`  missing ${doc.missing.map((item) => shortJson(item, 40)).join(", ")}`);
    }
  }
  const recipes = asRecord(state.docs.recipes);
  if (recipes !== null) {
    for (const [id, raw] of Object.entries(recipes).slice(-3)) {
      const recipe = asRecord(raw);
      if (recipe === null) continue;
      lines.push(
        `  stored ${id} model=${String(recipe.model ?? "")} bytesHash=${String(recipe.bytesHash ?? "").slice(0, 16)}`,
      );
    }
  }
  if (lines.length === 0) lines.push("（尚无 prompt/recipe 文档）");
  return lines;
}

function subagentSessions(state: TuiState): string[] {
  const sessions: string[] = [];
  const push = (id: unknown) => {
    if (typeof id === "string" && id !== "" && !sessions.includes(id)) sessions.push(id);
  };
  for (const task of state.tasks) {
    if (task.name !== "subagent") continue;
    const checkpoint = asRecord(task.checkpoint);
    if (checkpoint !== null) push(checkpoint.childSessionId);
    const result = asRecord(task.result);
    if (result !== null) push(result.sessionId);
  }
  const live = asRecord(state.docs.live);
  const tools = live !== null && Array.isArray(live.tools) ? live.tools : [];
  for (const tool of tools) {
    const record = asRecord(tool);
    if (record !== null) push(record.childSession);
  }
  return sessions;
}

export function InspectPanel({
  state,
  isActive,
  onClose,
  onOpenSubagent,
}: InspectPanelProps) {
  const [selected, setSelected] = useState(0);
  const subagents = subagentSessions(state);
  useInput(
    (input, key) => {
      if (key.escape || input === "q") {
        onClose();
        return;
      }
      if (subagents.length === 0) return;
      if (key.upArrow || input === "k") {
        setSelected((current) => Math.max(0, current - 1));
      } else if (key.downArrow || input === "j") {
        setSelected((current) => Math.min(subagents.length - 1, current + 1));
      } else if (key.return) {
        const target = subagents[Math.min(selected, subagents.length - 1)];
        if (target !== undefined) onOpenSubagent?.(target);
      }
    },
    { isActive },
  );
  const docEntries = Object.entries(state.docs).sort(([a], [b]) => a.localeCompare(b));
  const recentEvents = state.events.slice(-5);
  return (
    <Box flexDirection="column" borderStyle="round" borderColor="cyan" paddingX={1}>
      <Text bold color="cyan">
        检查面板（Tab/Esc 返回）
      </Text>
      <Text bold>任务 ({state.tasks.length})</Text>
      {state.tasks.length === 0 ? (
        <Text dimColor>（无任务）</Text>
      ) : (
        state.tasks.map((task) => (
          <Text key={task.id}>
            {task.id} · {task.name} · {task.status}
            {task.phase !== undefined ? ` · ${task.phase}` : ""}
            {task.owner != null ? ` · owner=${String(task.owner)}` : ""}
            {Array.isArray(task.waitingOn) && task.waitingOn.length > 0
              ? ` · waitingOn=${task.waitingOn.join(",")}`
              : ""}
            {typeof task.attempt === "number" ? ` · attempt=${task.attempt}` : ""}
          </Text>
        ))
      )}
      <Text bold>文档 ({docEntries.length})</Text>
      {docEntries.length === 0 ? (
        <Text dimColor>（无文档）</Text>
      ) : (
        docEntries.map(([name, value]) => (
          <Text key={name}>
            {name}: {docSummary(name, value)}
          </Text>
        ))
      )}
      <Text bold>Recipe</Text>
      {recipeView(state).map((line, index) => (
        <Text key={`recipe-${index}`}>{line}</Text>
      ))}
      <Text bold>子代理会话 ({subagents.length})</Text>
      {subagents.length === 0 ? (
        <Text dimColor>（无）</Text>
      ) : (
        subagents.map((sessionId, index) => (
          <Text key={sessionId} color={index === selected ? "cyan" : undefined}>
            {index === selected ? "› " : "  "}
            {sessionId}（Enter 只读打开）
          </Text>
        ))
      )}
      <Text bold>最近事件 ({recentEvents.length})</Text>
      {recentEvents.length === 0 ? (
        <Text dimColor>（无事件）</Text>
      ) : (
        recentEvents.map((event, index) => (
          <Text key={`event-${index}`} dimColor>
            {String(event.type ?? "?")} {event.session !== undefined ? `session=${String(event.session)}` : ""}
          </Text>
        ))
      )}
    </Box>
  );
}
