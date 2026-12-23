// 工具清单增量：run 首个请求固定 tools 数组；后续只追加 tool_addition/tool_removal 块。
export interface PromptToolState {
  name: string;
  origin: string;
  description: string;
  parameters: Record<string, unknown>;
  requires: string[];
  readOnly: boolean;
  requiresApproval: boolean;
  replayClass: string;
  outputSchema?: Record<string, unknown> | null;
  hash: string;
}

export interface ToolDeltaResult {
  knownTools: Record<string, string>;
  blocks: Record<string, unknown>[];
}

function toolDefinition(tool: PromptToolState): Record<string, unknown> {
  return {
    name: tool.name,
    description: tool.description,
    parameters: tool.parameters,
    requires: tool.requires,
    readOnly: tool.readOnly,
    requiresApproval: tool.requiresApproval,
    replayClass: tool.replayClass,
  };
}

export function computeToolDeltas(
  knownTools: Record<string, string>,
  currentTools: PromptToolState[],
): ToolDeltaResult {
  const nextKnown: Record<string, string> = { ...knownTools };
  const blocks: Record<string, unknown>[] = [];
  const currentByName = new Map<string, PromptToolState>();
  for (const tool of currentTools) currentByName.set(tool.name, tool);
  const additions: Record<string, unknown>[] = [];
  for (const tool of currentTools) {
    const previousHash = knownTools[tool.name];
    if (previousHash === tool.hash) continue;
    // 新工具或定义变化 → addition；若之前存在同名的旧定义，先移除旧名再添加。
    if (previousHash !== undefined && previousHash !== tool.hash) {
      blocks.push({ type: "tool_removal", names: [tool.name] });
    }
    additions.push(toolDefinition(tool));
    nextKnown[tool.name] = tool.hash;
  }
  const removals: string[] = [];
  for (const name of Object.keys(knownTools)) {
    if (!currentByName.has(name)) {
      removals.push(name);
      delete nextKnown[name];
    }
  }
  if (removals.length > 0) blocks.push({ type: "tool_removal", names: removals.sort() });
  if (additions.length > 0) blocks.push({ type: "tool_addition", tools: additions });
  return { knownTools: nextKnown, blocks };
}

export function stableJson(value: unknown): string {
  if (value === null || typeof value !== "object") return JSON.stringify(value) ?? "null";
  if (Array.isArray(value)) return "[" + value.map((item) => stableJson(item)).join(",") + "]";
  const record = value as Record<string, unknown>;
  const keys = Object.keys(record).filter((key) => record[key] !== undefined).sort();
  return "{" + keys.map((key) => JSON.stringify(key) + ":" + stableJson(record[key])).join(",") + "}";
}

export function hashTool(tool: Omit<PromptToolState, "hash">, hash64: (text: string) => string): string {
  const base: Record<string, unknown> = {
    name: tool.name,
    origin: tool.origin,
    description: tool.description,
    parameters: tool.parameters,
    requires: tool.requires,
    readOnly: tool.readOnly,
    requiresApproval: tool.requiresApproval,
    replayClass: tool.replayClass,
  };
  if (tool.outputSchema !== undefined && tool.outputSchema !== null) {
    base.outputSchema = tool.outputSchema;
  }
  return hash64(stableJson(base));
}
