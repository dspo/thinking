import { describe, expect, test } from "bun:test";
import {
  applyEvent,
  applyOpenView,
  applyResponse,
  cacheHitRate,
  clearPendingGate,
  contextTokens,
  createInitialState,
  isBusy,
  livePartialText,
  livePartialThinking,
  pendingGate,
  runFailureInfo,
  sessionTitle,
  type TuiState,
} from "../../tui/src/store.ts";

const sessionId = "0190f0e0-0000-7000-8000-000000000001";

function seeded() {
  let state = createInitialState();
  state = applyResponse(state, "listSessions", {
    id: 1,
    ok: true,
    result: {
      sessions: [
        { sessionId, title: "Fixture", cwd: "/tmp", model: "mock-1", updatedAt: 10 },
      ],
    },
  });
  return state;
}

describe("tui store", () => {
  test("listSessions 响应填充会话并保持选择边界", () => {
    const state = seeded();
    expect(state.sessions).toHaveLength(1);
    expect(state.sessions[0]?.title).toBe("Fixture");
    expect(state.sessionIndex).toBe(0);
    expect(state.screen).toBe("sessions");
  });

  test("openView 响应建立窗口、docs、tasks 与 wake", () => {
    const state = applyResponse(
      seeded(),
      "openView",
      {
        id: 2,
        ok: true,
        result: {
          viewId: "view-1",
          cursor: 4,
          entries: [
            { id: "e-1-0", kind: "user", body: { message: { role: "user", content: "hi" } }, parentId: null, seq: 1 },
          ],
          before: "e-0-0",
          docs: {
            meta: { title: "Fixture" },
            live: { status: "idle", tools: [] },
            usage: { input: 100, cacheRead: 300, cacheWrite: 100, contextTokens: 512 },
          },
          tasks: [{ id: "t-1-0", name: "generation", status: "pending" }],
          wake: { active: false, at: null },
        },
      },
      { session: sessionId },
    );
    expect(state.screen).toBe("transcript");
    expect(state.activeSessionId).toBe(sessionId);
    expect(state.viewId).toBe("view-1");
    expect(state.cursor).toBe(4);
    expect(state.entries.map((entry) => entry.id)).toEqual(["e-1-0"]);
    expect(state.before).toBe("e-0-0");
    expect(state.docs.meta).toEqual({ title: "Fixture" });
    expect(state.tasks[0]?.name).toBe("generation");
    expect(sessionTitle(state)).toBe("Fixture");
    expect(contextTokens(state)).toBe(512);
    expect(cacheHitRate(state)).toBeCloseTo(300 / 500);
    expect(isBusy(state)).toBe(false);
  });

  test("view.commit 追加/去重/dropped、更新 docs/tasks/before 并清理 live partial", () => {
    let state = applyOpenView(
      seeded(),
      {
        viewId: "view-1",
        cursor: 1,
        entries: [
          { id: "e-1-0", kind: "user", body: {}, parentId: null, seq: 1 },
        ],
        before: null,
        docs: { live: { status: "idle", tools: [] } },
        tasks: [],
        wake: { active: false, at: null },
      },
      sessionId,
    );
    state = applyEvent(state, {
      type: "live.patch",
      session: sessionId,
      runId: "run-1",
      seq: 1,
      deltas: [{ target: "partial:0.0.text", append: "Hel" }],
    });
    expect(livePartialText(state)).toBe("Hel");

    state = applyEvent(state, {
      type: "view.commit",
      view: "view-1",
      session: sessionId,
      seq: 3,
      entries: [
        { id: "e-1-0", kind: "user", body: {}, parentId: null, seq: 1 },
        { id: "e-2-1", kind: "assistant", body: {}, parentId: "e-1-0", seq: 2 },
      ],
      before: "e-0-0",
      docs: [
        { name: "live", value: { status: "running", tools: [{ callId: "c1" }] } },
        { name: "usage", value: { input: 10, cacheRead: 10, cacheWrite: 0 } },
      ],
      tasks: [{ id: "t-1-0", name: "generation", status: "running" }],
      dropped: ["e-0-0"],
    });

    expect(state.cursor).toBe(3);
    expect(state.before).toBe("e-0-0");
    expect(state.entries.map((entry) => entry.id)).toEqual(["e-1-0", "e-2-1"]);
    expect(state.docs.live).toEqual({ status: "running", tools: [{ callId: "c1" }] });
    expect(state.docs.usage).toEqual({ input: 10, cacheRead: 10, cacheWrite: 0 });
    expect(state.tasks).toEqual([
      { id: "t-1-0", name: "generation", status: "running" },
    ]);
    expect(livePartialText(state)).toBe("");
    expect(isBusy(state)).toBe(true);
  });

  test("live.patch 按 runId/target 累加、replace 覆盖、live.close 移除", () => {
    let state = seeded();
    state = applyOpenView(
      state,
      { viewId: "view-1", cursor: 0, entries: [], before: null, docs: {}, tasks: [], wake: { active: false, at: null } },
      sessionId,
    );
    state = applyEvent(state, {
      type: "live.patch",
      session: sessionId,
      runId: "run-a",
      seq: 1,
      deltas: [
        { target: "partial:0.0.text", append: "hello" },
        { target: "partial:0.0.thinking", append: "think" },
        { target: "tools.call_1.output", append: "out" },
      ],
    });
    state = applyEvent(state, {
      type: "live.patch",
      session: sessionId,
      runId: "run-a",
      seq: 2,
      deltas: [{ target: "partial:0.0.text", append: " world" }],
      replace: [{ target: "tools.call_1.output", value: "replaced" }],
    });
    expect(livePartialText(state)).toBe("hello world");
    expect(livePartialThinking(state)).toBe("think");
    expect(state.livePartial[0]?.targets["tools.call_1.output"]).toBe("replaced");

    state = applyEvent(state, { type: "live.close", session: sessionId, runId: "run-a" });
    expect(state.livePartial).toHaveLength(0);
    expect(livePartialText(state)).toBe("");
  });

  test("wake、task.changed、error 与 pendingGate 清理", () => {
    let state = applyOpenView(
      seeded(),
      {
        viewId: "view-1",
        cursor: 0,
        entries: [],
        before: null,
        docs: { live: { status: "waiting", pendingGate: { tool: "bash", args: { cmd: "ls" }, key: "approval:abc" } } },
        tasks: [],
        wake: { active: false, at: null },
      },
      sessionId,
    );
    expect(pendingGate(state)?.tool).toBe("bash");
    expect(isBusy(state)).toBe(true);

    state = applyEvent(state, { type: "wake", session: sessionId, active: true, at: 123 });
    expect(state.wake).toEqual({ active: true, at: 123 });

    state = applyEvent(state, {
      type: "task.changed",
      session: sessionId,
      task: { id: "t-1-0", name: "generation", status: "done" },
    });
    expect(state.tasks[0]?.status).toBe("done");

    state = applyEvent(state, { type: "error", session: sessionId, code: "E_TEST", message: "boom" });
    expect(state.lastError).toBe("E_TEST: boom");

    state = clearPendingGate(state);
    expect(pendingGate(state)).toBeNull();
  });

  test("失败响应保留旧的 lastError，成功命令清除；loadEarlier 前插去重", () => {
    let state = applyOpenView(
      seeded(),
      {
        viewId: "view-1",
        cursor: 2,
        entries: [{ id: "e-2-0", kind: "user", body: {}, parentId: null, seq: 2 }],
        before: "e-1-0",
        docs: {},
        tasks: [],
        wake: { active: false, at: null },
      },
      sessionId,
    );
    state = applyResponse(state, "sendInput", {
      id: 9,
      ok: false,
      error: { code: "no_generation_extension", message: "missing" },
    });
    expect(state.lastError).toBe("no_generation_extension: missing");

    state = applyResponse(
      state,
      "loadEarlier",
      {
        id: 10,
        ok: true,
        result: {
          items: [
            { id: "e-1-0", kind: "user", body: {}, parentId: null, seq: 1 },
            { id: "e-2-0", kind: "user", body: {}, parentId: null, seq: 2 },
          ],
          before: null,
        },
      },
    );
    expect(state.entries.map((entry) => entry.id)).toEqual(["e-1-0", "e-2-0"]);
    expect(state.before).toBeNull();
    expect(state.lastError).toBeNull();
  });
  test("runFailureInfo 提取 live.runFailure 与 resilience.lastError", () => {
    const failed: TuiState = {
      ...createInitialState(),
      docs: {
        live: {
          status: "idle",
          runFailure: "model_error",
          resilience: { lastError: "HTTP 403" },
        },
      },
    };
    expect(runFailureInfo(failed)).toEqual({ failure: "model_error", detail: "HTTP 403" });
    const running: TuiState = { ...failed, docs: { live: { status: "running" } } };
    expect(runFailureInfo(running)).toBeNull();
    expect(runFailureInfo(createInitialState())).toBeNull();
  });

});
