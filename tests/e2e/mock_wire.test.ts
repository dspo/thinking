import { afterAll, describe, expect, test } from "bun:test";
import {
  anthropicText,
  anthropicToolUse,
  createMockWire,
  sseEvent,
} from "./mock_wire.ts";

const wire = createMockWire();

afterAll(() => wire.stop());

describe("e2e mock wire", () => {
  test("SSE 文本/工具/摘要/空应答格式", () => {
    expect(sseEvent("ping", "{}")).toBe("event: ping\ndata: {}\n\n");
    expect(anthropicText("hi")).toContain("event: message_stop");
    const tool = anthropicToolUse("call_1", "Read", { path: "a.txt" });
    expect(tool).toContain('"type":"tool_use"');
    expect(tool).toContain('"partial_json"');
  });

  test("默认脚本多轮：Read → Edit → steer 完成 → after compact", async () => {
    const first = await fetch(`${wire.url}/v1/e2e`, { method: "POST", body: "hello" });
    const firstText = await first.text();
    expect(firstText).toContain('"name":"Read"');
    expect(firstText).toContain('"partial_json"');

    const second = await fetch(`${wire.url}/v1/e2e`, {
      method: "POST",
      body: "tool_result call_read hello",
    });
    expect(await second.text()).toContain('"name":"Edit"');

    const third = await fetch(`${wire.url}/v1/e2e`, {
      method: "POST",
      body: "STEER_MARKER",
    });
    expect(await third.text()).toContain("e2e multi done");

    const summary = await fetch(`${wire.url}/v1/e2e`, {
      method: "POST",
      body: "You compress conversations into structured summaries here",
    });
    expect(await summary.text()).toContain("E2E_SUMMARY");

    const after = await fetch(`${wire.url}/v1/e2e`, {
      method: "POST",
      body: "after compact",
    });
    expect(await after.text()).toContain("after compact reply");

    const empty = await fetch(`${wire.url}/v1/empty`, { method: "POST", body: "x" });
    expect((await empty.text()).length).toBeGreaterThan(0);
    const missing = await fetch(`${wire.url}/v1/404`, { method: "POST", body: "x" });
    expect(missing.status).toBe(404);
  });
});
