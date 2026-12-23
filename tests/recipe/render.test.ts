import { describe, expect, test } from "bun:test";
import { renderWireBody, type RenderInput } from "../../extensions/generation/src/render.ts";

function baseInput(overrides: Partial<RenderInput> = {}): RenderInput {
  return {
    wire: "anthropic-messages",
    model: "mock-model",
    provider: "mock",
    effort: "medium",
    maxTokens: 1024,
    systemText: "SYS",
    tools: [
      { name: "Read", description: "Read", parameters: { type: "object" } },
      { name: "Write", description: "Write", parameters: { type: "object" } },
    ],
    entries: [
      { id: "e-1", kind: "user", body: { message: { role: "user", content: "hello" } } },
    ],
    ...overrides,
  };
}

describe("recipe rendering (9 scenarios)", () => {
  test("1 normal anthropic: sections/tools/messages 与 cache_control 断点", () => {
    const body = JSON.parse(renderWireBody(baseInput()));
    expect(body.model).toBe("mock-model");
    expect(body.max_tokens).toBe(1024);
    expect(body.stream).toBe(true);
    expect(body.system).toEqual([{ type: "text", text: "SYS", cache_control: { type: "ephemeral" } }]);
    expect(body.tools[1].cache_control).toEqual({ type: "ephemeral" });
    expect(body.tools[1].input_schema).toEqual({ type: "object" });
    expect(body.messages[body.messages.length - 1].content[0].cache_control).toEqual({ type: "ephemeral" });
  });

  test("2 tool addition/removal：顶层 tools 数组不变，delta 块追加在消息尾部", () => {
    const input = baseInput({
      toolDeltas: [
        { type: "tool_removal", names: ["Write"] },
        { type: "tool_addition", tools: [{ name: "Added", description: "A", parameters: {} }] },
      ],
    });
    const body = JSON.parse(renderWireBody(input));
    expect(body.tools.map((tool: { name: string }) => tool.name)).toEqual(["Read", "Write"]);
    const last = body.messages[body.messages.length - 1];
    expect(last.role).toBe("assistant");
    expect(last.content).toEqual(input.toolDeltas);
  });

  test("3 system 变更反映在 system section", () => {
    const first = JSON.parse(renderWireBody(baseInput({ systemText: "SYS A" })));
    const second = JSON.parse(renderWireBody(baseInput({ systemText: "SYS B" })));
    expect(first.system[0].text).toBe("SYS A");
    expect(second.system[0].text).toBe("SYS B");
  });

  test("4 compaction/context_edit 元数据不进请求投影", () => {
    const input = baseInput({
      entries: [
        { id: "e-1", kind: "user", body: { message: { role: "user", content: "hello" } } },
        { id: "e-2", kind: "compaction", body: { summary: "S", head: "e-1" } },
        { id: "e-3", kind: "context_edit", body: { target: "e-1", replacement: "X" } },
      ],
    });
    const body = JSON.parse(renderWireBody(input));
    expect(body.messages).toHaveLength(1);
    expect(body.messages[0].content[0].text).toBe("hello");
  });

  test("5 retry 相同输入逐字节一致", () => {
    const first = renderWireBody(baseInput());
    const second = renderWireBody(baseInput());
    expect(first).toBe(second);
  });

  test("6 steering/reinject 尾部 user 消息与 tool_result 映射", () => {
    const input = baseInput({
      entries: [
        { id: "e-1", kind: "user", body: { message: { role: "user", content: "one" } } },
        {
          id: "e-2",
          kind: "assistant",
          body: { message: { role: "assistant", content: [{ type: "tool_use", id: "c1", name: "Read", input: { path: "/a" } }] } },
        },
        { id: "e-3", kind: "tool_result", body: { toolUseId: "c1", content: "ok", isError: false } },
        { id: "e-4", kind: "user", body: { message: { role: "user", content: "steer" } } },
      ],
      reinject: "<harness type=\"project_instructions\">R</harness>",
    });
    const body = JSON.parse(renderWireBody(input));
    const roles = body.messages.map((m: { role: string }) => m.role);
    expect(roles).toEqual(["user", "assistant", "user", "user", "user"]);
    expect(body.messages[2].content[0]).toMatchObject({ type: "tool_result", tool_use_id: "c1", content: "ok" });
    expect(body.messages[4].content[0].text).toContain("project_instructions");
  });

  test("7 fork/resume 前缀消息渲染确定性", () => {
    const prefix = [
      { id: "e-1", kind: "user", body: { message: { role: "user", content: "p1" } } },
      { id: "e-2", kind: "assistant", body: { message: { role: "assistant", content: [{ type: "text", text: "a1" }] } } },
    ];
    const forked = [...prefix, { id: "e-3", kind: "user", body: { message: { role: "user", content: "p2" } } }];
    const bodyFork = JSON.parse(renderWireBody(baseInput({ entries: forked })));
    expect(bodyFork.messages[0].content).toBe("p1");
    expect(bodyFork.messages[1].content[0].text).toBe("a1");
    expect(bodyFork.messages[2].content[0].text).toBe("p2");
    expect(renderWireBody(baseInput({ entries: forked }))).toBe(renderWireBody(baseInput({ entries: forked })));
  });

  test("8 openai-completions：system/tools/tool_calls/reasoning_effort/usage", () => {
    const input = baseInput({
      wire: "openai-completions",
      entries: [
        { id: "e-1", kind: "user", body: { message: { role: "user", content: "hi" } } },
        {
          id: "e-2",
          kind: "assistant",
          body: {
            message: {
              role: "assistant",
              content: [
                { type: "thinking", thinking: "hmm" },
                { type: "text", text: "doing" },
                { type: "tool_use", id: "c1", name: "Read", input: { path: "/a" } },
              ],
            },
          },
        },
        { id: "e-3", kind: "tool_result", body: { toolUseId: "c1", content: "ok", isError: false } },
      ],
    });
    const body = JSON.parse(renderWireBody(input));
    expect(body.stream_options).toEqual({ include_usage: true });
    expect(body.reasoning_effort).toBe("medium");
    expect(body.messages[0]).toEqual({ role: "system", content: "SYS" });
    expect(body.messages[1]).toEqual({ role: "user", content: "hi" });
    expect(body.messages[2].role).toBe("assistant");
    expect(body.messages[2].reasoning_content).toBe("hmm");
    expect(body.messages[2].tool_calls[0]).toEqual({
      id: "c1",
      type: "function",
      function: { name: "Read", arguments: '{"path":"/a"}' },
    });
    expect(body.messages[3]).toEqual({ role: "tool", tool_call_id: "c1", content: "ok" });
    expect(body.tools[0]).toEqual({
      type: "function",
      function: { name: "Read", description: "Read", parameters: { type: "object" } },
    });
  });

  test("9 openai-responses：instructions/input/function_call/provider_state replay", () => {
    const input = baseInput({
      wire: "openai-responses",
      effort: "max",
      entries: [
        { id: "e-1", kind: "user", body: { message: { role: "user", content: "hi" } } },
        {
          id: "e-2",
          kind: "assistant",
          body: {
            message: {
              role: "assistant",
              content: [
                { type: "provider_state", provider: "openai-responses", items: [{ id: "rs_1", type: "reasoning" }] },
                { type: "tool_use", id: "c1", name: "Read", input: { path: "/a" } },
              ],
            },
          },
        },
        { id: "e-3", kind: "tool_result", body: { toolUseId: "c1", content: "ok", isError: false } },
      ],
    });
    const body = JSON.parse(renderWireBody(input));
    expect(body.instructions).toBe("SYS");
    expect(body.reasoning).toEqual({ effort: "high", summary: "auto" });
    expect(body.input[0]).toEqual({ role: "user", content: [{ type: "input_text", text: "hi" }] });
    expect(body.input[1]).toEqual({ id: "rs_1", type: "reasoning" });
    expect(body.input[2]).toEqual({ type: "function_call", call_id: "c1", name: "Read", arguments: '{"path":"/a"}' });
    expect(body.input[3]).toEqual({ type: "function_call_output", call_id: "c1", output: "ok" });
    expect(body.tools[0]).toEqual({ type: "function", name: "Read", description: "Read", parameters: { type: "object" } });
    expect(body.max_output_tokens).toBe(1024);
  });
});
