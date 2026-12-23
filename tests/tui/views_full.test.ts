import { describe, expect, test } from "bun:test";
import { createElement } from "react";
import { renderToString } from "ink";
import {
  LoginViewModel,
  applyLoginEvent,
  emptyState as emptyLoginState,
  isSafeLoginUri,
  type LoginBackendEvent,
  type LoginViewState,
} from "../../extensions/providers/opencode/login_ui.ts";
import { osc52Copy, osc8Link, stripOsc } from "../../tui/src/osc.ts";
import {
  applyEvent,
  applyResponse,
  applySubagentOpen,
  closeLogin,
  closeSubagent,
  createInitialState,
  inboxItems,
  setPane,
  togglePane,
  type TuiState,
} from "../../tui/src/store.ts";
import { HelpOverlay } from "../../tui/src/views/HelpOverlay.tsx";
import { InspectPanel } from "../../tui/src/views/InspectPanel.tsx";
import { LoginCard } from "../../tui/src/views/LoginCard.tsx";
import { QueuePanel } from "../../tui/src/views/QueuePanel.tsx";
import { SubagentView } from "../../tui/src/views/SubagentView.tsx";
import { UncertainCard, isUncertainEntry } from "../../tui/src/views/UncertainCard.tsx";
import type { ViewEntry } from "../../tui/src/store.ts";

function stripAnsi(text: string): string {
  return stripOsc(text.replace(/\u001B\[[0-9;?]*[ -/]*[@-~]/g, ""));
}

const sessionId = "0190f0e0-0000-7000-8000-000000000014";

function providersFixture() {
  return [
    { id: "opencode-go", label: "OpenCode Go", authed: false },
    {
      id: "opencode",
      label: "OpenCode Zen",
      authed: true,
      email: "dev@example.com",
      orgName: "Fixture Org",
    },
  ];
}

function loginState(
  kind: Exclude<LoginViewState["kind"], "hidden">,
  extra: Partial<LoginBackendEvent> = {},
): LoginViewState {
  const form = applyLoginEvent(emptyLoginState(), {
    state: "form",
    providers: providersFixture(),
  });
  if (kind === "form") return form;
  const event: LoginBackendEvent = { state: kind, ...extra };
  return applyLoginEvent(form, event);
}

function baseState(): TuiState {
  let state = createInitialState();
  state = applyResponse(
    state,
    "openView",
    {
      id: 1,
      ok: true,
      result: {
        viewId: "view-1",
        cursor: 3,
        entries: [],
        before: null,
        docs: {
          meta: { title: "Fixture" },
          live: { status: "running", tools: [{ callId: "c1", childSession: "child-live" }] },
          inbox: [
            { id: "inbox-1", kind: "prompt", content: "queued prompt", state: "queued", seq: 1 },
            { id: "inbox-2", kind: "steer", content: "steer now", state: "queued", seq: 2 },
            { id: "inbox-3", kind: "follow_up", content: "after done", state: "delivered", seq: 3 },
          ],
          prompt: {
            recipeId: "r-9",
            sections: [
              { name: "identity", origin: "instructions", hash: "hash-section-123456" },
            ],
            tools: [{ name: "Bash", origin: "coding", hash: "hash-tool-abcdef" }],
            missing: [],
          },
          textfile: { "src/a.ts": { hash: "abc" } },
          usage: { input: 10, output: 5, cacheRead: 15, cacheWrite: 0 },
        },
        tasks: [
          {
            id: "t-1-0",
            name: "generation",
            status: "running",
            phase: "prepare",
            owner: "self",
            waitingOn: ["signal:approval"],
            attempt: 2,
          },
          {
            id: "t-2-0",
            name: "subagent",
            status: "waiting",
            checkpoint: { childSessionId: "child-task", name: "explore" },
          },
        ],
        wake: { active: true, at: 500 },
      },
    },
    { session: sessionId },
  );
  return state;
}

describe("tui login view model and store events", () => {
  test("LoginViewModel form→code→success→error 状态机与命令", () => {
    const model = new LoginViewModel();
    expect(model.state.kind).toBe("hidden");
    expect(model.openForm()).toEqual({ cmd: "login" });
    model.handleEvent({ state: "form", providers: providersFixture() });
    expect(model.state.kind).toBe("form");
    expect(model.state.providers).toHaveLength(2);
    expect(model.providerStatusText(model.state.providers[0]!)).toBe("未登录");
    expect(model.providerStatusText(model.state.providers[1]!)).toBe(
      "已登录（dev@example.com @ Fixture Org）",
    );
    expect(model.selectProvider("opencode-go")).toEqual({
      cmd: "login_select",
      provider: "opencode-go",
    });
    model.openApiKey("opencode-go");
    expect(model.state.apiKeyProvider).toBe("opencode-go");
    expect(model.submitApiKey("   ")).toBeNull();
    expect(model.submitApiKey(" sk-test ")).toEqual({
      cmd: "login_api_key",
      provider: "opencode-go",
      apiKey: "sk-test",
    });
    model.handleEvent({
      state: "code",
      provider: "opencode-go",
      userCode: "ABCD-1234",
      verificationUri: "https://console.opencode.ai/device",
      expiresAt: 123456,
    });
    expect(model.state.kind).toBe("code");
    expect(model.state.apiKeyProvider).toBe("");
    expect(model.copyCode()).toBe("ABCD-1234");
    expect(model.state.copied).toBe(true);
    expect(model.cancel()).toEqual({ cmd: "login_cancel" });
    model.handleEvent({
      state: "success",
      provider: "opencode",
      email: "dev@example.com",
      orgName: "Fixture Org",
    });
    expect(model.state.kind).toBe("success");
    expect(model.accountLine()).toBe("dev@example.com @ Fixture Org");
    expect(model.providerLabel("opencode")).toBe("OpenCode Zen");
    expect(model.retryProvider()).toBe("opencode");
    model.handleEvent({ state: "error", provider: "opencode", error: "network_down" });
    expect(model.state.kind).toBe("error");
    expect(model.state.error).toBe("network_down");
    expect(model.retryProvider()).toBe("opencode");
    model.handleEvent({ state: "expired", provider: "opencode-go" });
    expect(model.state.kind).toBe("expired");
    expect(model.handleEvent).toBeDefined();
    model.reset();
    expect(model.state.kind).toBe("hidden");
    expect(isSafeLoginUri("https://console.opencode.ai/device")).toBe(true);
    expect(isSafeLoginUri("https://evil.example/device")).toBe(false);
    expect(isSafeLoginUri("http://console.opencode.ai/device")).toBe(false);
  });

  test("store event 折叠 login/models/opencode_usage 与 closeLogin", () => {
    let state = baseState();
    expect(state.login.kind).toBe("hidden");
    state = applyEvent(state, {
      type: "event",
      session: sessionId,
      name: "login",
      payload: { state: "form", providers: providersFixture() },
    });
    expect(state.login.kind).toBe("form");
    expect(state.login.providers).toHaveLength(2);
    state = applyEvent(state, {
      type: "event",
      session: sessionId,
      name: "login",
      payload: {
        state: "code",
        provider: "opencode-go",
        userCode: "CODE-1",
        verificationUri: "https://console.opencode.ai/device",
      },
    });
    expect(state.login.kind).toBe("code");
    expect(state.login.userCode).toBe("CODE-1");
    state = applyEvent(state, {
      type: "event",
      session: sessionId,
      name: "models",
      payload: { source: "thinking", ok: true, items: [{ id: "m1" }, { id: "m2" }] },
    });
    expect(state.models).toHaveLength(2);
    state = applyEvent(state, {
      type: "event",
      session: sessionId,
      name: "opencode_usage",
      payload: { ok: true, usage: { rolling: 1 } },
    });
    expect(state.lastUsage).toEqual({ ok: true, usage: { rolling: 1 } });
    state = closeLogin(state);
    expect(state.login.kind).toBe("hidden");
    // 其他会话的 login 事件不影响当前会话状态
    const before = state;
    state = applyEvent(state, {
      type: "event",
      session: "other-session",
      name: "login",
      payload: { state: "form", providers: [] },
    });
    expect(state).toBe(before);
  });

  test("LoginCard 渲染 form/code/success/error/cancelled/expired", () => {
    const form = loginState("form");
    form.apiKeyProvider = "";
    const formOut = stripAnsi(
      renderToString(
        createElement(LoginCard, { login: form, isActive: false, onCommand: () => {} }),
        { columns: 100 },
      ),
    );
    expect(formOut).toContain("OpenCode 登录");
    expect(formOut).toContain("OpenCode Go");
    expect(formOut).toContain("未登录");
    expect(formOut).toContain("dev@example.com @ Fixture Org");
    expect(formOut).toContain("Enter 发起登录");
    expect(formOut).toContain("a API Key");

    const code = loginState("code", {
      provider: "opencode-go",
      userCode: "UVW-XYZ",
      verificationUri: "https://console.opencode.ai/device",
      expiresAt: 1234,
    });
    const codeOut = stripAnsi(
      renderToString(
        createElement(LoginCard, { login: code, isActive: false, onCommand: () => {} }),
        { columns: 100 },
      ),
    );
    expect(codeOut).toContain("UVW-XYZ");
    expect(codeOut).toContain("https://console.opencode.ai/device");
    expect(codeOut).toContain("OSC 52");
    expect(codeOut).toContain("o 打开链接");

    const success = loginState("success", {
      provider: "opencode",
      email: "dev@example.com",
      orgName: "Fixture Org",
    });
    const successOut = stripAnsi(
      renderToString(
        createElement(LoginCard, { login: success, isActive: false, onCommand: () => {} }),
        { columns: 100 },
      ),
    );
    expect(successOut).toContain("已登录");
    expect(successOut).toContain("dev@example.com @ Fixture Org");

    const error = loginState("error", { provider: "opencode", error: "network_down" });
    const errorOut = stripAnsi(
      renderToString(
        createElement(LoginCard, { login: error, isActive: false, onCommand: () => {} }),
        { columns: 100 },
      ),
    );
    expect(errorOut).toContain("network_down");
    expect(errorOut).toContain("r 重试");

    for (const kind of ["cancelled", "expired"] as const) {
      const state = loginState(kind, { provider: "opencode" });
      const out = stripAnsi(
        renderToString(
          createElement(LoginCard, { login: state, isActive: false, onCommand: () => {} }),
          { columns: 100 },
        ),
      );
      expect(out).toContain(kind === "cancelled" ? "已取消" : "登录已过期");
      expect(out).toContain("r 重新登录");
    }

    const hiddenOut = renderToString(
      createElement(LoginCard, {
        login: emptyLoginState(),
        isActive: false,
        onCommand: () => {},
      }),
      { columns: 80 },
    );
    expect(hiddenOut).toBe("");
  });

  test("OSC 52 剪贴板序列与 OSC 8 链接", () => {
    const sequence = osc52Copy("ABCD-1234");
    expect(sequence).toBe("\u001b]52;c;QUJDRC0xMjM0\u0007");
    expect(stripOsc(osc8Link("链接", "https://example.com"))).toBe("链接");
    expect(osc8Link("x", "")).toBe("x");
  });
});

describe("tui queue/inspect/subagent/help/uncertain", () => {
  test("QueuePanel 展示 inbox 并区分 busy 发送模式", () => {
    const busy = baseState();
    expect(inboxItems(busy)).toHaveLength(3);
    const busyOut = stripAnsi(
      renderToString(createElement(QueuePanel, { state: busy }), { columns: 100 }),
    );
    expect(busyOut).toContain("队列");
    expect(busyOut).toContain("2 待处理 / 3");
    expect(busyOut).toContain("queued prompt");
    expect(busyOut).toContain("steer now");
    expect(busyOut).toContain("after done");
    expect(busyOut).toContain("Enter follow_up");
    expect(busyOut).toContain("Ctrl+G steer");
    expect(busyOut).toContain("Ctrl+C abort");

    const idle: TuiState = {
      ...busy,
      wake: { active: false, at: null },
      docs: { ...busy.docs, live: { status: "idle", tools: [] } },
    };
    const idleOut = stripAnsi(
      renderToString(createElement(QueuePanel, { state: idle }), { columns: 100 }),
    );
    expect(idleOut).toContain("Enter 发送 prompt");
    expect(idleOut).not.toContain("Ctrl+G steer");
    const none: TuiState = { ...idle, docs: { ...idle.docs, inbox: [] } };
    expect(
      renderToString(createElement(QueuePanel, { state: none }), { columns: 100 }),
    ).toBe("");
  });

  test("UncertainCard 识别 uncertain 结果并渲染 r/s 提示", () => {
    const toolEntry: ViewEntry = {
      id: "e-1",
      kind: "tool_result",
      body: {
        toolUseId: "call_u",
        name: "Bash",
        content: "effect_uncertain",
        isError: true,
        details: { uncertain: true, code: "effect_uncertain" },
      },
      parentId: null,
      seq: 1,
    };
    expect(isUncertainEntry(toolEntry)).toBe(true);
    const customEntry: ViewEntry = {
      id: "e-2",
      kind: "custom",
      body: { customType: "event:effect_uncertain", data: {} },
      parentId: null,
      seq: 2,
    };
    expect(isUncertainEntry(customEntry)).toBe(true);
    const normalEntry: ViewEntry = {
      id: "e-3",
      kind: "tool_result",
      body: { content: "ok", isError: false },
      parentId: null,
      seq: 3,
    };
    expect(isUncertainEntry(normalEntry)).toBe(false);
    const out = stripAnsi(
      renderToString(createElement(UncertainCard, { entry: toolEntry }), { columns: 100 }),
    );
    expect(out).toContain("effect_uncertain");
    expect(out).toContain("call_u");
    expect(out).toContain("r 重试");
    expect(out).toContain("s 跳过");
  });

  test("SubagentView 只读渲染子会话转录与返回提示", () => {
    const state = baseState();
    state.subagent = applySubagentOpen(
      state,
      {
        viewId: "view-child",
        cursor: 1,
        entries: [
          {
            id: "e-child-1",
            kind: "user",
            body: { message: { role: "user", content: "explore child task" } },
            parentId: null,
            seq: 1,
          },
          {
            id: "e-child-2",
            kind: "assistant",
            body: {
              message: {
                role: "assistant",
                content: [{ type: "text", text: "child answer" }],
              },
            },
            parentId: "e-child-1",
            seq: 2,
          },
        ],
        before: null,
        docs: { meta: { title: "Child" } },
        tasks: [],
        wake: { active: false, at: null },
      },
      "child-task",
    ).subagent!;
    const out = stripAnsi(
      renderToString(
        createElement(SubagentView, {
          state,
          tab: state.subagent,
          isActive: false,
          onClose: () => {},
        }),
        { columns: 100 },
      ),
    );
    expect(out).toContain("子代理会话（只读）");
    expect(out).toContain("explore");
    expect(out).toContain("child-task");
    expect(out).toContain("explore child task");
    expect(out).toContain("child answer");
    expect(out).toContain("Esc 返回");
    expect(out).not.toContain("输入消息…");
  });

  test("InspectPanel 展示 tasks/docs/recipe 与子代理会话", () => {
    const state = baseState();
    const out = stripAnsi(
      renderToString(
        createElement(InspectPanel, {
          state,
          isActive: false,
          onClose: () => {},
        }),
        { columns: 120 },
      ),
    );
    expect(out).toContain("检查面板");
    expect(out).toContain("t-1-0");
    expect(out).toContain("generation");
    expect(out).toContain("owner=self");
    expect(out).toContain("waitingOn=signal:approval");
    expect(out).toContain("attempt=2");
    expect(out).toContain("prompt:");
    expect(out).toContain("recipeId r-9");
    expect(out).toContain("section identity");
    expect(out).toContain("hash-section");
    expect(out).toContain("tool Bash");
    expect(out).toContain("hash-tool-ab");
    expect(out).toContain("textfile:");
    expect(out).toContain("child-task");
    expect(out).toContain("child-live");
  });

  test("HelpOverlay 列出全部命令与关键快捷键", () => {
    const out = stripAnsi(
      renderToString(
        createElement(HelpOverlay, { isActive: false, onClose: () => {} }),
        { columns: 120 },
      ),
    );
    for (const command of [
      "/model",
      "/effort",
      "/compact",
      "/access",
      "/approval",
      "/fork",
      "/rename",
      "/export",
      "/login",
      "/new",
      "/sessions",
      "/inspect",
      "/help",
      "/quit",
    ]) {
      expect(out).toContain(command);
    }
    expect(out).toContain("Shift+Enter");
    expect(out).toContain("Ctrl+G");
    expect(out).toContain("Ctrl+C");
    expect(out).toContain("审批");
    expect(out).toContain("子代理");
  });

  test("store pane 切换、子代理打开/关闭与 asSubagent openView 响应", () => {
    let state = baseState();
    expect(state.pane).toBe("transcript");
    state = togglePane(state);
    expect(state.pane).toBe("inspect");
    state = setPane(state, "transcript");
    expect(state.pane).toBe("transcript");
    state = applyResponse(
      state,
      "openView",
      {
        id: 2,
        ok: true,
        result: {
          viewId: "view-child",
          cursor: 0,
          entries: [],
          before: null,
          docs: {},
          tasks: [],
          wake: { active: false, at: null },
        },
      },
      { session: "child-task", asSubagent: true, readOnly: true },
    );
    expect(state.subagent?.sessionId).toBe("child-task");
    expect(state.activeSessionId).toBe(sessionId);
    state = closeSubagent(state);
    expect(state.subagent).toBeNull();
  });
});
