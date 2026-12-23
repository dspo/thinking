// 九段系统提示词装配（extensions.md §3）：确定性、空段省略、每 run 快照。
import {
  buildAddendumSection,
  buildEnvironmentSection,
  buildToolsSection,
  CONTEXT_MANAGEMENT_SECTION_TEXT,
  DISCIPLINE_SECTION_TEXT,
  FINISHING_SECTION_TEXT,
  HARNESS_SECTION_TEXT,
  PREAMBLE_TEXT,
} from "../../instructions/src/sections.ts";
import { hashTool, stableJson, type PromptToolState } from "./tool_delta.ts";

export interface PromptSectionState {
  name: string;
  origin: string;
  text: string;
  hash: string;
}

export interface PromptState {
  sections: PromptSectionState[];
  tools: PromptToolState[];
  systemText: string;
  toolDeltas: Record<string, unknown>[];
  knownTools: Record<string, string>;
  lastReinjectedCompactionId: string;
  pendingReinject: string;
}

interface DocEnvelope {
  value?: unknown;
}

function docOf(ctx: StepCtx, name: string): Record<string, unknown> {
  const session = (ctx.session ?? {}) as { docs?: Record<string, DocEnvelope | unknown> };
  const envelope = session.docs?.[name];
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as DocEnvelope).value
      : envelope;
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

export function hashText(ctx: StepCtx, text: string): string {
  return ctx.hash64(text);
}

export function promptTools(ctx: StepCtx): PromptToolState[] {
  const tools: PromptToolState[] = [];
  for (const raw of ctx.registryTools()) {
    if (!raw || typeof raw.name !== "string") continue;
    const base: Omit<PromptToolState, "hash"> = {
      name: raw.name,
      origin: typeof raw.origin === "string" ? raw.origin : "",
      description: typeof raw.description === "string" ? raw.description : "",
      parameters: raw.parameters && typeof raw.parameters === "object"
        ? (raw.parameters as Record<string, unknown>)
        : {},
      requires: Array.isArray(raw.requires) ? raw.requires.filter((x): x is string => typeof x === "string") : [],
      readOnly: raw.readOnly === true,
      requiresApproval: raw.requiresApproval === true,
      replayClass: typeof raw.replayClass === "string" ? raw.replayClass : "pure",
    };
    const rawSchema = (raw as { outputSchema?: unknown }).outputSchema;
    if (rawSchema && typeof rawSchema === "object" && !Array.isArray(rawSchema)) {
      base.outputSchema = rawSchema as Record<string, unknown>;
    }
    tools.push({ ...base, hash: hashTool(base, (text) => ctx.hash64(text)) });
  }
  return tools;
}

export async function buildPromptState(ctx: StepCtx): Promise<PromptState> {
  const meta = docOf(ctx, "meta");
  const agent = docOf(ctx, "agent");
  const session = (ctx.session ?? {}) as { host?: { platform?: string; shell?: string } };
  const host = session.host ?? {};
  const registrySections = await ctx.renderRegistrySections();
  const tools = promptTools(ctx);
  const sections: PromptSectionState[] = [];
  const add = (name: string, origin: string, text: string | undefined): void => {
    if (text === undefined || text === "") return;
    const trimmed = text.trim() !== "" ? text : "";
    if (trimmed === "") return;
    sections.push({ name, origin, text: trimmed, hash: ctx.hash64(trimmed) });
  };
  add("preamble", "builtin", PREAMBLE_TEXT);
  add("tools", "builtin", buildToolsSection(tools));
  add("harness", "builtin", HARNESS_SECTION_TEXT);
  add("environment", "builtin", buildEnvironmentSection(meta, host));
  for (const section of registrySections) {
    add(section.name, section.origin, section.text);
  }
  add("discipline", "builtin", DISCIPLINE_SECTION_TEXT);
  add("finishing", "builtin", FINISHING_SECTION_TEXT);
  add("context-management", "builtin", CONTEXT_MANAGEMENT_SECTION_TEXT);
  add("addendum", "agent", buildAddendumSection(agent));
  const systemText = sections.map((section) => section.text).join("\n\n");
  const knownTools: Record<string, string> = {};
  for (const tool of tools) knownTools[tool.name] = tool.hash;
  return {
    sections,
    tools,
    systemText,
    toolDeltas: [],
    knownTools,
    lastReinjectedCompactionId: "",
    pendingReinject: "",
  };
}

export function renderToolListForBody(tools: PromptToolState[]): Record<string, unknown>[] {
  return tools.map((tool) => ({
    name: tool.name,
    description: tool.description,
    input_schema: tool.parameters,
  }));
}
