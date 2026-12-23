import { MICROCOMPACT_KEEP_RECENT_GROUPS, MICROCOMPACT_MIN_TOKEN_SAVINGS } from "./policy.ts";

export const CLEARED_TOOL_RESULT_TEXT = "[Old tool result content cleared]";

export interface MicroEntry {
  id?: string;
  kind?: string;
  body?: Record<string, unknown>;
  seq?: number;
}

export interface MicrocompactPlan {
  targets: string[];
  edits: { target: string; replacement: string }[];
  savingsTokens: number;
  groupCount: number;
  keptGroups: number;
}

interface Group {
  results: MicroEntry[];
}

function hasImageBlock(content: unknown): boolean {
  if (!Array.isArray(content)) return false;
  return content.some((block) => {
    return block && typeof block === "object" && (block as Record<string, unknown>).type === "image";
  });
}

function contentText(content: unknown): string {
  if (typeof content === "string") return content;
  if (Array.isArray(content)) {
    const parts: string[] = [];
    for (const raw of content) {
      if (!raw || typeof raw !== "object") continue;
      const block = raw as Record<string, unknown>;
      if (block.type === "text" && typeof block.text === "string") parts.push(block.text);
    }
    return parts.join("");
  }
  return "";
}

function hasToolUse(entry: MicroEntry): boolean {
  if (entry.kind !== "assistant") return false;
  const message = entry.body?.message;
  if (!message || typeof message !== "object") return false;
  const content = (message as Record<string, unknown>).content;
  if (!Array.isArray(content)) return false;
  return content.some((block) => {
    return block && typeof block === "object" && (block as Record<string, unknown>).type === "tool_use";
  });
}

export function planMicrocompact(entries: MicroEntry[], existingEdits: Set<string>): MicrocompactPlan {
  const groups: Group[] = [];
  let current: Group | null = null;
  for (const entry of entries) {
    if (entry.kind === "custom" || entry.kind === "usage" || entry.kind === "context_edit" || entry.kind === "compaction") {
      continue;
    }
    if (hasToolUse(entry)) {
      current = { results: [] };
      groups.push(current);
      continue;
    }
    if (entry.kind === "tool_result") {
      if (current === null) {
        current = { results: [] };
        groups.push(current);
      }
      current.results.push(entry);
      continue;
    }
    current = null;
  }
  const start = Math.max(0, groups.length - MICROCOMPACT_KEEP_RECENT_GROUPS);
  const targets: string[] = [];
  let savings = 0;
  const clearedTokens = Math.ceil(CLEARED_TOOL_RESULT_TEXT.length / 4);
  for (let i = 0; i < start; i += 1) {
    for (const entry of groups[i].results) {
      const id = typeof entry.id === "string" ? entry.id : "";
      if (id === "" || existingEdits.has(id)) continue;
      const body = entry.body ?? {};
      if (body.isError === true) continue;
      const content = body.content;
      if (hasImageBlock(content)) continue;
      const text = contentText(content);
      if (text === "" || text === CLEARED_TOOL_RESULT_TEXT) continue;
      const tokens = Math.ceil(text.length / 4);
      const saving = tokens - clearedTokens;
      if (saving <= 0) continue;
      targets.push(id);
      savings += saving;
    }
  }
  if (savings < MICROCOMPACT_MIN_TOKEN_SAVINGS) {
    return { targets: [], edits: [], savingsTokens: 0, groupCount: groups.length, keptGroups: Math.min(groups.length, MICROCOMPACT_KEEP_RECENT_GROUPS) };
  }
  return {
    targets,
    edits: targets.map((target) => ({ target, replacement: CLEARED_TOOL_RESULT_TEXT })),
    savingsTokens: savings,
    groupCount: groups.length,
    keptGroups: Math.min(groups.length, MICROCOMPACT_KEEP_RECENT_GROUPS),
  };
}
