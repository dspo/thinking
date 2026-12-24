import { describe, expect, test } from "bun:test";
import { createElement } from "react";
import { renderToString } from "ink";
import { ApprovalCard } from "../../tui/src/views/ApprovalCard.tsx";
import { Composer } from "../../tui/src/views/Composer.tsx";
import { StatusBar } from "../../tui/src/views/StatusBar.tsx";
import { Transcript, TranscriptEntry } from "../../tui/src/views/Transcript.tsx";
import {
  applyEvent,
  applyOpenView,
  createInitialState,
  type TuiState,
} from "../../tui/src/store.ts";

function stripAnsi(text: string): string {
  return text.replace(/\u001B\[[0-9;?]*[ -/]*[@-~]/g, "");
}

const sessionId = "0190f0e0-0000-7000-8000-000000000002";

function fixtureState(): TuiState {
  let state = createInitialState();
  state = {
    ...state,
    sessions: [
      {
        sessionId,
        title: "Fixture Session",
        cwd: "/tmp",
        model: "mock-model",
        updatedAt: 100,
      },
    ],
  };
  state = applyOpenView(
    state,
    {
      viewId: "view-1",
      cursor: 4,
      entries: [
        {
          id: "e-1-0",
          kind: "user",
          body: { message: { role: "user", content: "hello fixture" } },
          parentId: null,
          seq: 1,
        },
        {
          id: "e-2-0",
          kind: "assistant",
          body: {
            message: {
              role: "assistant",
              content: [
                { type: "thinking", thinking: "pondering" },
                { type: "text", text: "# Answer\n\n- first\n- second" },
                { type: "tool_use", id: "call_1", name: "bash", input: { cmd: "ls" } },
              ],
            },
          },
          parentId: "e-1-0",
          seq: 2,
        },
        {
          id: "e-3-0",
          kind: "tool_result",
          body: { toolUseId: "call_1", name: "bash", content: "file.txt\n", isError: false },
          parentId: "e-2-0",
          seq: 3,
        },
        {
          id: "e-4-0",
          kind: "compaction",
          body: { summary: "compressed history", head: "e-3-0" },
          parentId: "e-3-0",
          seq: 4,
        },
      ],
      before: null,
      docs: {
        meta: { title: "Fixture Session" },
        agent: { provider: "mock", model: "mock-model", effort: "medium" },
        live: { status: "running", tools: [{ callId: "call_1", name: "bash", status: "running" }] },
        usage: { input: 100, cacheRead: 300, cacheWrite: 100, contextTokens: 800 },
      },
      tasks: [],
      wake: { active: true, at: 1234 },
    },
    sessionId,
  );
  state = applyEvent(state, {
    type: "live.patch",
    session: sessionId,
    runId: "run-1",
    seq: 1,
    deltas: [
      { target: "partial:0.0.text", append: "streaming **draft**" },
      { target: "partial:0.0.thinking", append: "draft thought" },
    ],
  });
  return state;
}

describe("tui views snapshot", () => {
  test("Transcript 渲染已提交条目、工具卡、压缩分隔与流式草稿", () => {
    const state = fixtureState();
    const output = stripAnsi(
      renderToString(createElement(Transcript, { state }), { columns: 100 }),
    );
    expect(output).toContain("hello fixture");
    expect(output).toContain("Assistant".toLowerCase());
    expect(output).toContain("Answer");
    expect(output).toContain("first");
    expect(output).toContain("bash");
    expect(output).toContain("file.txt");
    expect(output).toContain("compressed");
    expect(output).toContain("streaming");
    expect(output).toContain("draft");
    expect(output).toContain("draft thought");
    const again = stripAnsi(
      renderToString(createElement(Transcript, { state }), { columns: 100 }),
    );
    expect(output).toBe(again);
  });

  test("StatusBar 展示标题、模型、运行态、上下文与缓存命中", () => {
    const state = fixtureState();
    const output = stripAnsi(
      renderToString(createElement(StatusBar, { state }), { columns: 120 }),
    );
    expect(output).toContain("Fixture Session");
    expect(output).toContain("mock / mock-model / effort:medium");
    expect(output).toContain("running");
    expect(output).toContain("ctx 800 tok");
    expect(output).toContain("cache 60%");
    expect(output).toContain("active@1234");
  });

  test("ApprovalCard 渲染工具、key 与 allow/deny 提示", () => {
    const output = stripAnsi(
      renderToString(
        createElement(ApprovalCard, {
          gate: { key: "approval:abc", tool: "bash", args: { cmd: "rm -rf tmp" } },
          isActive: false,
          onDecision: () => {},
        }),
        { columns: 80 },
      ),
    );
    expect(output).toContain("bash");
    expect(output).toContain("rm -rf tmp");
    expect(output).toContain("approval:abc");
    expect(output).toContain("允许");
    expect(output).toContain("拒绝");
  });

  test("Composer 渲染提示与按键说明", () => {
    const output = stripAnsi(
      renderToString(
        createElement(Composer, {
          busy: true,
          isActive: false,
          onSubmit: () => {},
          onAbort: () => {},
          onExit: () => {},
        }),
        { columns: 80 },
      ),
    );
    expect(output).toContain("排队");
    expect(output).toContain("Ctrl+G steer");
    expect(output).toContain("Ctrl+C abort");
  });
  test("custom 事件（event:login/models）不进入对话转录；uncertain 仍渲染卡片", () => {
    const loginEntry = {
      id: "e-custom-1",
      kind: "custom",
      body: { customType: "event:login", data: { state: "form" } },
      parentId: null,
      seq: 1,
    };
    const modelsEntry = {
      id: "e-custom-2",
      kind: "custom",
      body: { customType: "event:models", data: { items: [] } },
      parentId: null,
      seq: 2,
    };
    expect(renderToString(createElement(TranscriptEntry, { entry: loginEntry }))).toBe("");
    expect(renderToString(createElement(TranscriptEntry, { entry: modelsEntry }))).toBe("");
    const uncertain = {
      id: "e-custom-3",
      kind: "custom",
      body: { customType: "event:effect_uncertain", data: {} },
      parentId: null,
      seq: 3,
    };
    const out = stripAnsi(renderToString(createElement(TranscriptEntry, { entry: uncertain })));
    expect(out).toContain("effect_uncertain");
  });

});
