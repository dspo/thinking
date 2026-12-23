// 统一请求渲染：projection entries + recipe/tool deltas/reinject → 方言 body。
import { renderAnthropicBody, type RenderMessage, type RenderTool } from "./wire_anthropic.ts";
import { renderOpenAiCompletionsBody, renderOpenAiResponsesBody } from "./wire_openai.ts";

export interface RenderEntry {
  id?: string;
  kind?: string;
  body?: Record<string, unknown>;
  seq?: number;
}

export interface WireToolState {
  name: string;
  description: string;
  parameters: Record<string, unknown>;
}

export interface RenderInput {
  wire: string;
  model: string;
  provider?: string;
  effort?: string;
  maxTokens: number;
  systemText: string;
  tools: WireToolState[];
  entries: RenderEntry[];
  toolDeltas?: Record<string, unknown>[];
  reinject?: string;
  cacheBreakpoints?: string[];
  responseFormat?: Record<string, unknown> | null;
}

function messageText(body: Record<string, unknown> | undefined): string {
  if (!body) return "";
  const message = body.message;
  if (!message || typeof message !== "object") return "";
  const content = (message as Record<string, unknown>).content;
  if (typeof content === "string") return content;
  if (!Array.isArray(content)) return "";
  const parts: string[] = [];
  for (const raw of content) {
    if (raw && typeof raw === "object") {
      const block = raw as Record<string, unknown>;
      if (block.type === "text" && typeof block.text === "string") parts.push(block.text);
    }
  }
  return parts.join("");
}

export function projectEntriesToMessages(
  entries: RenderEntry[],
  toolDeltas: Record<string, unknown>[],
  reinject: string,
): RenderMessage[] {
  const messages: RenderMessage[] = [];
  let index = 0;
  while (index < entries.length) {
    const entry = entries[index];
    const body = entry.body ?? {};
    if (entry.kind === "custom" && body.customType === "thinking.reminder") {
      const data = body.data;
      const text = data && typeof data === "object"
        ? (data as Record<string, unknown>).text
        : undefined;
      if (typeof text === "string" && text !== "") messages.push({ role: "user", content: text });
      index += 1;
      continue;
    }
    if (entry.kind === "user") {
      const text = messageText(body);
      if (text !== "") messages.push({ role: "user", content: text });
      index += 1;
      continue;
    }
    if (entry.kind === "assistant") {
      const content = body.message && typeof body.message === "object"
        ? (body.message as Record<string, unknown>).content
        : undefined;
      if (typeof content === "string") {
        if (content !== "") messages.push({ role: "assistant", content });
      } else if (Array.isArray(content)) {
        const blocks: Record<string, unknown>[] = [];
        for (const raw of content) {
          if (!raw || typeof raw !== "object") continue;
          const block = raw as Record<string, unknown>;
          if (block.type === "text" && typeof block.text === "string" && block.text !== "") {
            blocks.push({ type: "text", text: block.text });
          } else if (block.type === "tool_use") {
            blocks.push({ type: "tool_use", id: block.id, name: block.name, input: block.input ?? {} });
          } else if (block.type === "thinking" && typeof block.thinking === "string") {
            const item: Record<string, unknown> = { type: "thinking", thinking: block.thinking };
            if (typeof block.signature === "string") item.signature = block.signature;
            blocks.push(item);
          } else if (block.type === "provider_state") {
            blocks.push({ ...block });
          }
        }
        if (blocks.length > 0) messages.push({ role: "assistant", content: blocks });
      }
      index += 1;
      continue;
    }
    if (entry.kind === "tool_result") {
      const results: Record<string, unknown>[] = [];
      while (index < entries.length && entries[index].kind === "tool_result") {
        const resultBody = entries[index].body ?? {};
        const item: Record<string, unknown> = {
          type: "tool_result",
          tool_use_id: typeof resultBody.toolUseId === "string" ? resultBody.toolUseId : "",
          content: resultBody.content ?? "",
        };
        if (resultBody.isError === true) item.is_error = true;
        results.push(item);
        index += 1;
      }
      if (results.length > 0) messages.push({ role: "user", content: results });
      continue;
    }
    index += 1;
  }
  if (toolDeltas.length > 0) {
    messages.push({ role: "assistant", content: toolDeltas.map((block) => ({ ...block })) });
  }
  if (reinject !== "") messages.push({ role: "user", content: reinject });
  return messages;
}

export function renderWireBody(input: RenderInput): string {
  const messages = projectEntriesToMessages(
    input.entries,
    input.toolDeltas ?? [],
    input.reinject ?? "",
  );
  const tools: RenderTool[] = input.tools.map((tool) => ({
    name: tool.name,
    description: tool.description,
    parameters: tool.parameters,
  }));
  const cacheBreakpoints = input.cacheBreakpoints ?? ["system-end", "tools-last", "last-user-end"];
  if (input.wire === "openai-completions") {
    return renderOpenAiCompletionsBody({
      model: input.model,
      maxTokens: input.maxTokens,
      systemText: input.systemText,
      tools,
      messages,
      effort: input.effort ?? "off",
      cacheBreakpoints,
      responseFormat: input.responseFormat ?? null,
    });
  }
  if (input.wire === "openai-responses") {
    return renderOpenAiResponsesBody({
      model: input.model,
      maxTokens: input.maxTokens,
      systemText: input.systemText,
      tools,
      messages,
      effort: input.effort ?? "off",
      cacheBreakpoints,
      responseFormat: input.responseFormat ?? null,
    });
  }
  return renderAnthropicBody({
    model: input.model,
    maxTokens: input.maxTokens,
    systemText: input.systemText,
    tools,
    messages,
    cacheBreakpoints,
  });
}
