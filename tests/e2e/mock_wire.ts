// 可复用的 mock LLM wire（Anthropic SSE / 脚本化多轮），供 Bun 侧 e2e/手测与文档示例使用。
//
// 用法（独立运行）：
//   bun tests/e2e/mock_wire.ts --port 0
// 输出 `MOCK_WIRE_URL=http://127.0.0.1:<port>` 后保持服务。
//
// 也可 import { createMockWire, anthropicText, anthropicToolUse } 在 Bun 测试中起服务。

export function sseEvent(event: string, data: string): string {
  return `event: ${event}\ndata: ${data}\n\n`;
}

export function anthropicText(text: string): string {
  return (
    sseEvent(
      "message_start",
      JSON.stringify({
        type: "message_start",
        message: {
          id: "msg_mock",
          model: "mock-model",
          usage: { input_tokens: 5, cache_read_input_tokens: 0, cache_creation_input_tokens: 0 },
        },
      }),
    ) +
    sseEvent(
      "content_block_start",
      JSON.stringify({
        type: "content_block_start",
        index: 0,
        content_block: { type: "text", text: "" },
      }),
    ) +
    sseEvent(
      "content_block_delta",
      JSON.stringify({
        type: "content_block_delta",
        index: 0,
        delta: { type: "text_delta", text },
      }),
    ) +
    sseEvent(
      "content_block_stop",
      JSON.stringify({ type: "content_block_stop", index: 0 }),
    ) +
    sseEvent(
      "message_delta",
      JSON.stringify({
        type: "message_delta",
        delta: { stop_reason: "end_turn" },
        usage: { output_tokens: 2 },
      }),
    ) +
    sseEvent("message_stop", JSON.stringify({ type: "message_stop" }))
  );
}

export function anthropicToolUse(callId: string, name: string, input: unknown): string {
  const partial = JSON.stringify(input);
  const split = Math.floor(partial.length / 2);
  const chunks = [partial.slice(0, split), partial.slice(split)];
  let out =
    sseEvent(
      "message_start",
      JSON.stringify({
        type: "message_start",
        message: {
          id: "msg_tool",
          model: "mock-model",
          usage: { input_tokens: 6, cache_read_input_tokens: 0, cache_creation_input_tokens: 0 },
        },
      }),
    ) +
    sseEvent(
      "content_block_start",
      JSON.stringify({
        type: "content_block_start",
        index: 0,
        content_block: { type: "tool_use", id: callId, name, input: {} },
      }),
    );
  for (const chunk of chunks) {
    out += sseEvent(
      "content_block_delta",
      JSON.stringify({
        type: "content_block_delta",
        index: 0,
        delta: { type: "input_json_delta", partial_json: chunk },
      }),
    );
  }
  out +=
    sseEvent("content_block_stop", JSON.stringify({ type: "content_block_stop", index: 0 })) +
    sseEvent(
      "message_delta",
      JSON.stringify({
        type: "message_delta",
        delta: { stop_reason: "tool_use" },
        usage: { output_tokens: 3 },
      }),
    ) +
    sseEvent("message_stop", JSON.stringify({ type: "message_stop" }));
  return out;
}

export type MockWireHandler = (body: string, index: number, path: string) => string;

export interface MockWire {
  url: string;
  port: number;
  bodies: Map<string, string[]>;
  stop(): void;
}

const SUMMARY_MARKER = "You compress conversations into structured summaries";

/** 启动本地 mock wire；默认脚本覆盖多轮 tool_use/摘要/空应答。 */
export function createMockWire(handler?: MockWireHandler): MockWire {
  const bodies = new Map<string, string[]>();
  const server = Bun.serve({
    port: 0,
    hostname: "127.0.0.1",
    async fetch(request) {
      const url = new URL(request.url);
      const body = await request.text();
      const list = bodies.get(url.pathname) ?? [];
      list.push(body);
      bodies.set(url.pathname, list);
      const index = list.length;
      if (url.pathname === "/v1/empty") {
        return new Response(anthropicText(""), {
          headers: { "content-type": "text/event-stream" },
        });
      }
      if (url.pathname === "/v1/404") {
        return new Response(JSON.stringify({ error: { code: "not_found" } }), {
          status: 404,
          headers: { "content-type": "application/json" },
        });
      }
      if (body.includes(SUMMARY_MARKER) && url.pathname === "/v1/e2e") {
        return new Response(anthropicText("E2E_SUMMARY"), {
          headers: { "content-type": "text/event-stream" },
        });
      }
      const custom = handler?.(body, index, url.pathname);
      if (custom !== undefined) {
        return new Response(custom, { headers: { "content-type": "text/event-stream" } });
      }
      if (body.includes("after compact")) {
        return new Response(anthropicText("after compact reply"), {
          headers: { "content-type": "text/event-stream" },
        });
      }
      if (body.includes("STEER_MARKER")) {
        return new Response(anthropicText("e2e multi done"), {
          headers: { "content-type": "text/event-stream" },
        });
      }
      if (body.includes("call_read")) {
        return new Response(
          anthropicToolUse("call_edit", "Edit", { input: "placeholder" }),
          { headers: { "content-type": "text/event-stream" } },
        );
      }
      return new Response(
        anthropicToolUse("call_read", "Read", { path: "hello.txt" }),
        { headers: { "content-type": "text/event-stream" } },
      );
    },
  });
  const port = server.port;
  if (port === undefined) throw new Error("mock wire server did not expose a port");
  return {
    url: `http://127.0.0.1:${port}`,
    port,
    bodies,
    stop: () => server.stop(true),
  };
}

if (import.meta.main) {
  const wire = createMockWire();
  process.stdout.write(`MOCK_WIRE_URL=${wire.url}\n`);
  process.on("SIGTERM", () => {
    wire.stop();
    process.exit(0);
  });
}
