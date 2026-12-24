import { Box, Text, useApp, useInput } from "ink";
import { writeFileSync } from "node:fs";
import { resolve } from "node:path";
import { useCallback, useEffect, useRef, useState } from "react";
import {
  applyEvent,
  applyResponse,
  clearPendingGate,
  closeLogin,
  closeSubagent,
  activeModelKey,
  createInitialState,
  isBusy,
  pendingGate,
  runFailureInfo,
  setPane,
  togglePane,
  type TuiState,
} from "../store.ts";
import type { HostClient, SubmitResponse } from "../ffi.ts";
import type { LoginCommand } from "../../../extensions/providers/opencode/login_ui.ts";
import { providerForRoute, resolveModelArg } from "../models.ts";
import {
  exportFileName,
  parseSlashCommand,
  validateSlashCommand,
} from "../commands.ts";
import { ApprovalCard } from "./ApprovalCard.tsx";
import { Composer } from "./Composer.tsx";
import { HelpOverlay } from "./HelpOverlay.tsx";
import { InspectPanel } from "./InspectPanel.tsx";
import { LoginCard } from "./LoginCard.tsx";
import { ModelPicker } from "./ModelPicker.tsx";
import { QueuePanel } from "./QueuePanel.tsx";
import { SessionList } from "./SessionList.tsx";
import { StatusBar } from "./StatusBar.tsx";
import { SubagentView } from "./SubagentView.tsx";
import { Transcript } from "./Transcript.tsx";

export interface AppProps {
  client: HostClient;
  cwd: string;
  model?: string;
  provider?: string;
  pollMs?: number;
}

function errorText(response: SubmitResponse): string | null {
  if (response.ok) return null;
  if (response.error === undefined) return "unknown error";
  return `${response.error.code}: ${response.error.message}`;
}

function loginCommandInvocation(command: LoginCommand): {
  command: string;
  args: Record<string, unknown>;
} {
  switch (command.cmd) {
    case "login":
      return { command: "login", args: {} };
    case "login_select":
      return { command: "login_select", args: { provider: command.provider } };
    case "login_api_key":
      return {
        command: "login_api_key",
        args: { provider: command.provider, apiKey: command.apiKey },
      };
    case "login_cancel":
      return { command: "login_cancel", args: {} };
    default:
      return { command: "login", args: {} };
  }
}

export function App({ client, cwd, model, provider, pollMs = 33 }: AppProps) {
  const [state, setState] = useState<TuiState>(createInitialState);
  const [toast, setToast] = useState<string | null>(null);
  const [help, setHelp] = useState(false);
  const [modelPicker, setModelPicker] = useState<{ open: boolean; filter: string }>({
    open: false,
    filter: "",
  });
  const nextId = useRef(1);
  const pollBusy = useRef(false);
  const catalogInflight = useRef<Set<string>>(new Set());
  const { exit } = useApp();

  const runCommand = useCallback(
    (cmd: string, args: Record<string, unknown> = {}): SubmitResponse | null => {
      const id = nextId.current++;
      let response: SubmitResponse;
      try {
        response = client.submit({ id, cmd, ...args });
      } catch (error) {
        const message = error instanceof Error ? error.message : String(error);
        setState((prev) => ({ ...prev, lastError: message }));
        setToast(message);
        return null;
      }
      setState((prev) => applyResponse(prev, cmd, response, args));
      const failure = errorText(response);
      if (failure !== null) setToast(failure);
      else setToast(null);
      return response;
    },
    [client],
  );

  const requestCatalog = useCallback(
    (sessionId: string) => {
      if (sessionId === "" || catalogInflight.current.has(sessionId)) return;
      catalogInflight.current.add(sessionId);
      const response = runCommand("invoke", {
        session: sessionId,
        command: "catalog",
        args: {},
      });
      if (response?.ok !== true) catalogInflight.current.delete(sessionId);
    },
    [runCommand],
  );

  const openSession = useCallback(
    (sessionId: string) => {
      const response = runCommand("openView", { session: sessionId });
      if (response?.ok === true) requestCatalog(sessionId);
    },
    [requestCatalog, runCommand],
  );

  const createSession = useCallback(() => {
    const args: Record<string, unknown> = { cwd };
    if (model !== undefined && model !== "") args.model = model;
    if (provider !== undefined && provider !== "") args.provider = provider;
    const response = runCommand("createSession", args);
    if (response?.ok !== true) return;
    const sessionId = response.result?.sessionId;
    if (typeof sessionId === "string" && sessionId !== "") openSession(sessionId);
  }, [cwd, model, provider, openSession, runCommand]);

  useEffect(() => {
    const response = runCommand("listSessions");
    if (response?.ok !== true) return;
    const rawSessions = response.result?.sessions;
    if (!Array.isArray(rawSessions)) return;
    const first = rawSessions[0];
    if (typeof first === "object" && first !== null) {
      const sessionId = (first as Record<string, unknown>).sessionId;
      if (typeof sessionId === "string" && sessionId !== "") openSession(sessionId);
    }
  }, [openSession, runCommand]);

  useEffect(() => {
    const timer = setInterval(() => {
      if (pollBusy.current) return;
      pollBusy.current = true;
      try {
        const events = client.poll(64, 0);
        if (events.length > 0) {
          for (const event of events) {
            if (event.type === "event" && event.name === "models") {
              const sid = typeof event.session === "string" ? event.session : "";
              if (sid !== "") catalogInflight.current.delete(sid);
            }
          }
          setState((prev) => events.reduce(applyEvent, prev));
        }
      } catch (error) {
        const message = error instanceof Error ? error.message : String(error);
        setState((prev) => ({ ...prev, lastError: message }));
      } finally {
        pollBusy.current = false;
      }
    }, pollMs);
    return () => clearInterval(timer);
  }, [client, pollMs]);

  useEffect(() => {
    if (toast === null) return;
    const timer = setTimeout(() => setToast(null), 2500);
    return () => clearTimeout(timer);
  }, [toast]);

  const openSubagent = useCallback(
    (sessionId: string) => {
      if (sessionId === "") return;
      const response = runCommand("openView", {
        session: sessionId,
        readOnly: true,
        asSubagent: true,
      });
      if (response?.ok !== true) setToast("子代理会话打开失败");
    },
    [runCommand],
  );

  const handleLoginCommand = useCallback(
    (command: LoginCommand) => {
      const session = state.activeSessionId;
      if (session === null) return;
      const invocation = loginCommandInvocation(command);
      runCommand("invoke", {
        session,
        command: invocation.command,
        args: invocation.args,
      });
      if (command.cmd === "login_cancel") {
        setState((prev) => closeLogin(prev));
      }
    },
    [runCommand, state.activeSessionId],
  );

  const selectModel = useCallback(
    (routeKey: string, providerHint?: string) => {
      const session = state.activeSessionId;
      if (session === null) return;
      const resolvedProvider =
        providerHint !== undefined && providerHint !== ""
          ? providerHint
          : providerForRoute(state.models, routeKey);
      const args: Record<string, unknown> = { session, model: routeKey };
      if (resolvedProvider !== "") args.provider = resolvedProvider;
      const response = runCommand("setModel", args);
      if (response?.ok === true) {
        setModelPicker({ open: false, filter: "" });
        setToast(`已切换模型：${routeKey}`);
      }
    },
    [runCommand, state.activeSessionId, state.models],
  );

  const openModelPicker = useCallback(
    (filter: string) => {
      setModelPicker({ open: true, filter });
      const session = state.activeSessionId;
      if (session === null) return;
      if (
        (!state.modelsLoaded || !state.modelsOk || state.models.length === 0) &&
        !state.modelsPending
      ) {
        requestCatalog(session);
      }
    },
    [
      requestCatalog,
      state.activeSessionId,
      state.models.length,
      state.modelsLoaded,
      state.modelsOk,
      state.modelsPending,
    ],
  );

  const handleLoginClose = useCallback(() => {
    if (state.login.kind === "form" || state.login.kind === "code") {
      const session = state.activeSessionId;
      if (session !== null) {
        runCommand("invoke", { session, command: "login_cancel", args: {} });
      }
    }
    setState((prev) => closeLogin(prev));
  }, [runCommand, state.activeSessionId, state.login.kind]);

  const handleSlash = useCallback(
    (raw: string) => {
      const parsed = validateSlashCommand(raw);
      if (parsed === null) return;
      if (!parsed.valid) {
        setToast(parsed.error ?? "invalid command");
        return;
      }
      const session = state.activeSessionId;
      const arg = parsed.arg;
      switch (parsed.name) {
        case "new":
          createSession();
          return;
        case "sessions":
          if (state.viewId !== null) runCommand("closeView", { view: state.viewId });
          setState((prev) => ({
            ...prev,
            screen: "sessions",
            subagent: null,
            pane: "transcript",
          }));
          runCommand("listSessions");
          return;
        case "quit":
        case "exit":
          exit();
          return;
        case "help":
          setHelp(true);
          return;
        case "inspect":
          if (session !== null) setState((prev) => setPane(prev, "inspect"));
          return;
        case "model": {
          if (session === null) return;
          const choice = resolveModelArg(state.models, arg);
          if (choice.kind === "select") {
            selectModel(choice.routeKey, choice.provider);
            return;
          }
          if (choice.kind === "picker") {
            openModelPicker(choice.filter);
            return;
          }
          if (!choice.value.includes("/") && (!state.modelsLoaded || state.modelsPending)) {
            openModelPicker(choice.value);
            return;
          }
          const response = runCommand("setModel", { session, model: choice.value });
          if (response?.ok === true) setToast(`已设置模型：${choice.value}`);
          return;
        }
        case "effort":
          if (session === null) return;
          runCommand("setEffort", { session, effort: arg });
          return;
        case "compact":
          if (session === null) return;
          runCommand("compact", arg === "" ? { session } : { session, instructions: arg });
          return;
        case "rename":
          if (session === null) return;
          runCommand("rename", { session, title: arg });
          return;
        case "export": {
          if (session === null) return;
          const format = arg === "jsonl" ? "jsonl" : "markdown";
          const response = runCommand("export", { session, format });
          if (response?.ok !== true) return;
          const content = response.result?.content;
          if (typeof content !== "string") {
            setToast("导出失败：无内容");
            return;
          }
          try {
            const path = resolve(cwd, exportFileName(session, format));
            writeFileSync(path, content, "utf8");
            setToast(`已导出：${path}`);
          } catch (error) {
            const message = error instanceof Error ? error.message : String(error);
            setToast(`导出写入失败：${message}`);
          }
          return;
        }
        case "fork": {
          if (session === null) return;
          const response = runCommand(
            "fork",
            arg === "" ? { session } : { session, atEntryId: arg },
          );
          if (response?.ok !== true) return;
          const forked = response.result?.sessionId;
          if (typeof forked === "string" && forked !== "") openSession(forked);
          return;
        }
        case "access":
          if (session === null) return;
          runCommand("setAccess", { session, accessMode: arg });
          return;
        case "approval":
          if (session === null) return;
          runCommand("setAccess", { session, approvalMode: arg });
          return;
        case "login":
          if (session === null) return;
          runCommand("invoke", { session, command: "login", args: {} });
          return;
        default:
          setToast(`unknown command: /${parsed.name}`);
      }
    },
    [createSession, cwd, exit, openModelPicker, openSession, runCommand, selectModel, state],
  );

  const handleSend = useCallback(
    (text: string, mode: "prompt" | "steer" | "follow_up") => {
      if (parseSlashCommand(text) !== null) {
        handleSlash(text);
        return;
      }
      const session = state.activeSessionId;
      if (session === null) {
        setToast("没有打开的会话");
        return;
      }
      if (state.readOnly) {
        setToast("read_only: 只读会话不能发送输入");
        return;
      }
      runCommand("sendInput", { session, text, mode });
    },
    [handleSlash, runCommand, state.activeSessionId, state.readOnly],
  );

  const handleAbort = useCallback(() => {
    if (state.activeSessionId === null) return;
    runCommand("abort", { session: state.activeSessionId });
  }, [runCommand, state.activeSessionId]);

  const handleApproval = useCallback(
    (decision: "allow" | "deny", key: string) => {
      if (state.activeSessionId === null) return;
      const response = runCommand("approval", {
        session: state.activeSessionId,
        key,
        decision,
      });
      if (response?.ok === true) setState((prev) => clearPendingGate(prev));
    },
    [runCommand, state.activeSessionId],
  );

  const gate = pendingGate(state);
  const loginVisible = state.login.kind !== "hidden";
  const modelPickerOpen = modelPicker.open;
  const subagentTab = state.subagent;
  const failure = runFailureInfo(state);

  useEffect(() => {
    if (modelPickerOpen && (gate !== null || loginVisible)) {
      setModelPicker({ open: false, filter: "" });
    }
  }, [gate, loginVisible, modelPickerOpen]);

  useInput((input, key) => {
    if (key.ctrl && input === "l") {
      try {
        process.stdout.write("\u001b[2J\u001b[H");
      } catch {
        // 非 TTY 忽略清屏
      }
      return;
    }
    if (help) {
      if (key.escape || input === "?" || input === "q") setHelp(false);
      return;
    }
    if (state.screen === "sessions") {
      if (input === "?") setHelp(true);
      return;
    }
    if (gate !== null || loginVisible || modelPickerOpen) return;
    if (subagentTab !== null) {
      if (input === "?") setHelp(true);
      else if (key.escape) setState((prev) => closeSubagent(prev));
      return;
    }
    if (state.pane === "inspect") {
      if (input === "?") {
        setHelp(true);
        return;
      }
    }
    if (key.tab || input === "\t") {
      setState((prev) => togglePane(prev));
      return;
    }
    if (key.escape && state.pane === "inspect") {
      setState((prev) => setPane(prev, "transcript"));
      return;
    }
    if (key.pageUp && state.before !== null && state.viewId !== null) {
      runCommand("loadEarlier", { view: state.viewId, before: state.before });
    }
  });

  if (state.screen === "sessions") {
    return (
      <Box flexDirection="column">
        <StatusBar state={state} />
        <SessionList
          state={state}
          isActive={!help}
          onOpen={openSession}
          onNew={createSession}
          onQuit={() => exit()}
        />
        {toast !== null || state.lastError !== null ? (
          <Text color="red">{toast ?? state.lastError}</Text>
        ) : null}
        {help ? <HelpOverlay isActive onClose={() => setHelp(false)} /> : null}
      </Box>
    );
  }

  if (subagentTab !== null) {
    return (
      <Box flexDirection="column">
        <StatusBar state={state} />
        {help ? (
          <HelpOverlay isActive onClose={() => setHelp(false)} />
        ) : (
          <SubagentView
            state={state}
            tab={subagentTab}
            isActive
            onClose={() => setState((prev) => closeSubagent(prev))}
          />
        )}
        {toast !== null || state.lastError !== null ? (
          <Text color="red">{toast ?? state.lastError}</Text>
        ) : null}
      </Box>
    );
  }

  if (state.pane === "inspect") {
    return (
      <Box flexDirection="column">
        <StatusBar state={state} />
        {help ? (
          <HelpOverlay isActive onClose={() => setHelp(false)} />
        ) : (
          <InspectPanel
            state={state}
            isActive
            onClose={() => setState((prev) => setPane(prev, "transcript"))}
            onOpenSubagent={openSubagent}
          />
        )}
        {toast !== null || state.lastError !== null ? (
          <Text color="red">{toast ?? state.lastError}</Text>
        ) : null}
      </Box>
    );
  }

  return (
    <Box flexDirection="column">
      <StatusBar state={state} />
      <Transcript state={state} />
      <QueuePanel state={state} />
      {failure !== null && !help && !loginVisible && !modelPickerOpen ? (
        <Text color="red">
          模型运行失败：{failure.failure}
          {failure.detail !== "" ? ` · ${failure.detail}` : ""}
          {failure.failure === "no_model" ? "（请 /login 并 /model 选择模型）" : ""}
        </Text>
      ) : null}
      {gate !== null && !help && !loginVisible && !modelPickerOpen ? (
        <ApprovalCard
          gate={gate}
          isActive
          onDecision={(decision) => handleApproval(decision, gate.key)}
        />
      ) : null}
      {help ? (
        <HelpOverlay isActive onClose={() => setHelp(false)} />
      ) : loginVisible ? (
        <LoginCard
          login={state.login}
          isActive={!help}
          onCommand={handleLoginCommand}
          onClose={handleLoginClose}
          onOpenUri={(uri) => setToast(`打开登录链接：${uri}`)}
        />
      ) : modelPickerOpen ? (
        <ModelPicker
          models={state.models}
          currentModel={activeModelKey(state)}
          pending={state.modelsPending}
          loaded={state.modelsLoaded}
          ok={state.modelsOk}
          error={state.modelsError}
          initialFilter={modelPicker.filter}
          isActive={!help && gate === null}
          onSelect={(routeKey) => selectModel(routeKey)}
          onRefresh={() => {
            if (state.activeSessionId !== null) requestCatalog(state.activeSessionId);
          }}
          onClose={() => setModelPicker({ open: false, filter: "" })}
        />
      ) : (
        <Composer
          busy={isBusy(state)}
          isActive={!help && gate === null && !loginVisible && !modelPickerOpen}
          disabled={state.readOnly}
          onSubmit={handleSend}
          onAbort={handleAbort}
          onExit={() => exit()}
          onHelp={() => setHelp(true)}
        />
      )}
      {toast !== null || state.lastError !== null ? (
        <Text color="red">{toast ?? state.lastError}</Text>
      ) : null}
    </Box>
  );
}
