// Anthropic Messages wire 渲染（system sections、tools、messages、cache_control 断点）。
import { stableJson } from "./tool_delta.ts";

export interface RenderTool {
  name: string;
  description: string;
  parameters: Record<string, unknown>;
}

export interface RenderMessage {
  role: "user" | "assistant";
  content: string | Record<string, unknown>[];
}

export interface AnthropicWireInput {
  model: string;
  maxTokens: number;
  systemText: string;
  tools: RenderTool[];
  messages: RenderMessage[];
  cacheBreakpoints: string[];
}

export function renderAnthropicBody(input: AnthropicWireInput): string {
  const breakpoints = new Set(input.cacheBreakpoints);
  const system: Record<string, unknown>[] = [];
  if (input.systemText !== "") {
    const block: Record<string, unknown> = { type: "text", text: input.systemText };
    if (breakpoints.has("system-end")) block.cache_control = { type: "ephemeral" };
    system.push(block);
  }
  const tools = input.tools.map((tool, index) => {
    const item: Record<string, unknown> = {
      name: tool.name,
      description: tool.description,
      input_schema: tool.parameters,
    };
    if (breakpoints.has("tools-last") && index === input.tools.length - 1) {
      item.cache_control = { type: "ephemeral" };
    }
    return item;
  });
  const messages = input.messages.map((message, index) => {
    let content: unknown = message.content;
    if (breakpoints.has("last-user-end") && index === input.messages.length - 1 &&
        message.role === "user" && typeof message.content === "string") {
      content = [{
        type: "text",
        text: message.content,
        cache_control: { type: "ephemeral" },
      }];
    }
    return { role: message.role, content };
  });
  const body: Record<string, unknown> = {
    model: input.model,
    max_tokens: input.maxTokens,
    stream: true,
    messages,
  };
  if (system.length > 0) body.system = system;
  if (tools.length > 0) body.tools = tools;
  return stableJson(body);
}
