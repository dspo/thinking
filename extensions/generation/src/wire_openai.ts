// OpenAI Chat Completions 与 Responses 两 wire 渲染。
import { stableJson } from "./tool_delta.ts";
import type { RenderMessage, RenderTool } from "./wire_anthropic.ts";

export interface OpenAiWireInput {
  model: string;
  maxTokens: number;
  systemText: string;
  tools: RenderTool[];
  messages: RenderMessage[];
  effort: string;
  cacheBreakpoints: string[];
  responseFormat?: Record<string, unknown> | null;
}

function reasoningEffort(effort: string): string | undefined {
  if (effort === "low" || effort === "medium" || effort === "high") return effort;
  if (effort === "max") return "high";
  return undefined;
}

function blockText(content: string | Record<string, unknown>[]): string {
  if (typeof content === "string") return content;
  return content
    .filter((block) => block.type === "text" && typeof block.text === "string")
    .map((block) => block.text as string)
    .join("");
}

function contentBlocks(content: string | Record<string, unknown>[]): Record<string, unknown>[] {
  if (typeof content === "string") return [{ type: "text", text: content }];
  return content;
}

export function renderOpenAiCompletionsBody(input: OpenAiWireInput): string {
  const messages: Record<string, unknown>[] = [];
  if (input.systemText !== "") messages.push({ role: "system", content: input.systemText });
  for (const message of input.messages) {
    if (message.role === "user") {
      if (typeof message.content === "string") {
        messages.push({ role: "user", content: message.content });
        continue;
      }
      for (const block of message.content) {
        if (block.type === "tool_result") {
          const resultContent = block.content;
          messages.push({
            role: "tool",
            tool_call_id: block.tool_use_id,
            content: typeof resultContent === "string" ? resultContent : blockText(
              Array.isArray(resultContent) ? resultContent as Record<string, unknown>[] : "",
            ),
          });
        } else if (block.type === "tool_addition" || block.type === "tool_removal") {
          messages.push({ role: "user", content: `[${String(block.type)}] ${stableJson(block)}` });
        } else if (block.type === "text") {
          messages.push({ role: "user", content: String(block.text ?? "") });
        }
      }
      continue;
    }
    if (typeof message.content === "string") {
      messages.push({ role: "assistant", content: message.content });
      continue;
    }
    const toolCalls: Record<string, unknown>[] = [];
    const thinking: string[] = [];
    for (const block of message.content) {
      if (block.type === "tool_use") {
        toolCalls.push({
          id: block.id,
          type: "function",
          function: { name: block.name, arguments: stableJson(block.input ?? {}) },
        });
      } else if (block.type === "thinking" && typeof block.thinking === "string") {
        thinking.push(block.thinking);
      } else if (block.type === "tool_addition" || block.type === "tool_removal") {
        messages.push({ role: "assistant", content: `[${String(block.type)}] ${stableJson(block)}` });
      }
    }
    const assistant: Record<string, unknown> = { role: "assistant", content: blockText(message.content) };
    if (toolCalls.length > 0) assistant.tool_calls = toolCalls;
    if (thinking.length > 0) assistant.reasoning_content = thinking.join("\n");
    messages.push(assistant);
  }
  const body: Record<string, unknown> = {
    model: input.model,
    max_tokens: input.maxTokens,
    stream: true,
    stream_options: { include_usage: true },
    messages,
  };
  const effort = reasoningEffort(input.effort);
  if (effort !== undefined) body.reasoning_effort = effort;
  if (input.tools.length > 0) {
    body.tools = input.tools.map((tool) => ({
      type: "function",
      function: { name: tool.name, description: tool.description, parameters: tool.parameters },
    }));
  }
  if (input.responseFormat) body.response_format = input.responseFormat;
  return stableJson(body);
}

export function renderOpenAiResponsesBody(input: OpenAiWireInput): string {
  const items: Record<string, unknown>[] = [];
  const messageText = (content: string | Record<string, unknown>[]): string => blockText(content);
  for (const message of input.messages) {
    if (message.role === "user") {
      const blocks = contentBlocks(message.content);
      const inputs: Record<string, unknown>[] = [];
      for (const block of blocks) {
        if (block.type === "tool_result") {
          const resultContent = block.content;
          items.push({
            type: "function_call_output",
            call_id: block.tool_use_id,
            output: typeof resultContent === "string"
              ? resultContent
              : blockText(Array.isArray(resultContent) ? resultContent as Record<string, unknown>[] : ""),
          });
        } else if (block.type === "tool_addition" || block.type === "tool_removal") {
          items.push({
            type: "message",
            role: "user",
            content: [{ type: "input_text", text: `[${String(block.type)}] ${stableJson(block)}` }],
          });
        } else if (block.type === "text") {
          inputs.push({ type: "input_text", text: String(block.text ?? "") });
        } else if (block.type === "image") {
          inputs.push({
            type: "input_image",
            image_url: `data:${String(block.mimeType ?? "image/png")};base64,${String(block.data ?? "")}`,
          });
        }
      }
      if (inputs.length > 0) items.push({ role: "user", content: inputs });
      continue;
    }
    if (typeof message.content === "string") {
      items.push({ role: "assistant", content: [{ type: "output_text", text: message.content }] });
      continue;
    }
    const outputBlocks: Record<string, unknown>[] = [];
    for (const block of message.content) {
      if (block.type === "tool_use") {
        items.push({
          type: "function_call",
          call_id: block.id,
          name: block.name,
          arguments: stableJson(block.input ?? {}),
        });
      } else if (block.type === "text") {
        outputBlocks.push({ type: "output_text", text: String(block.text ?? "") });
      } else if (block.type === "provider_state" && Array.isArray(block.items)) {
        for (const item of block.items) {
          if (item && typeof item === "object") items.push(item as Record<string, unknown>);
        }
      } else if (block.type === "tool_addition" || block.type === "tool_removal") {
        items.push({
          type: "message",
          role: "assistant",
          content: [{ type: "output_text", text: `[${String(block.type)}] ${stableJson(block)}` }],
        });
      }
    }
    if (outputBlocks.length > 0) {
      items.push({ role: "assistant", content: outputBlocks });
    }
  }
  const body: Record<string, unknown> = {
    model: input.model,
    max_output_tokens: input.maxTokens,
    stream: true,
    input: items,
  };
  if (input.systemText !== "") body.instructions = input.systemText;
  if (input.tools.length > 0) {
    body.tools = input.tools.map((tool) => ({
      type: "function",
      name: tool.name,
      description: tool.description,
      parameters: tool.parameters,
    }));
  }
  const effort = reasoningEffort(input.effort);
  if (effort !== undefined) body.reasoning = { effort, summary: "auto" };
  if (input.responseFormat) {
    const format = input.responseFormat;
    if (format.type === "json_schema" && format.json_schema && typeof format.json_schema === "object") {
      const schema = format.json_schema as Record<string, unknown>;
      const textFormat: Record<string, unknown> = {
        type: "json_schema",
        name: schema.name,
        schema: schema.schema,
      };
      if (schema.strict === true) textFormat.strict = true;
      body.text = { format: textFormat };
    } else if (format.type === "json_object") {
      body.text = { format: { type: "json_object" } };
    }
  }
  return stableJson(body);
}
