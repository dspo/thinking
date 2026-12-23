import { Box, Text, useApp, useInput } from "ink";
import { useCallback, useEffect, useRef, useState } from "react";
import {
  applyEvent,
  applyResponse,
  clearPendingGate,
  createInitialState,
  isBusy,
  pendingGate,
  type TuiState,
} from "../store.ts";
import type { HostClient, SubmitResponse } from "../ffi.ts";
import { ApprovalCard } from "./ApprovalCard.tsx";
import { Composer } from "./Composer.tsx";
import { SessionList } from "./SessionList.tsx";
import { StatusBar } from "./StatusBar.tsx";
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

export function App({ client, cwd, model, provider, pollMs = 33 }: AppProps) {
  const [state, setState] = useState<TuiState>(createInitialState);
  const [toast, setToast] = useState<string | null>(null);
  const [help, setHelp] = useState(false);
  const nextId = useRef(1);
  const pollBusy = useRef(false);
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

  const openSession = useCallback(
    (sessionId: string) => {
      runCommand("openView", { session: sessionId });
    },
    [runCommand],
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

  useInput(
    (input, key) => {
      if (help && (key.escape || input === "?" || input === "q")) setHelp(false);
    },
    { isActive: help },
  );

  const handleSlash = useCallback(
    (raw: string) => {
      const body = raw.trim().slice(1);
      const space = body.search(/\s/);
      const name = space === -1 ? body : body.slice(0, space);
      const arg = space === -1 ? "" : body.slice(space + 1).trim();
      const session = state.activeSessionId;
      switch (name) {
        case "new":
          createSession();
          return;
        case "sessions":
          if (state.viewId !== null) runCommand("closeView", { view: state.viewId });
          setState((prev) => ({ ...prev, screen: "sessions" }));
          runCommand("listSessions");
          return;
        case "quit":
        case "exit":
          exit();
          return;
        case "help":
          setHelp(true);
          return;
        case "model":
          if (session === null || arg === "") {
            setToast("用法：/model <name>");
            return;
          }
          runCommand("setModel", { session, model: arg });
          return;
        case "effort":
          if (session === null || !["off", "low", "medium", "high", "max"].includes(arg)) {
            setToast("用法：/effort off|low|medium|high|max");
            return;
          }
          runCommand("setEffort", { session, effort: arg });
          return;
        case "compact":
          if (session === null) return;
          runCommand("compact", arg === "" ? { session } : { session, instructions: arg });
          return;
        case "rename":
          if (session === null || arg === "") {
            setToast("用法：/rename <title>");
            return;
          }
          runCommand("rename", { session, title: arg });
          return;
        case "export":
          if (session === null) return;
          runCommand("export", { session, format: arg === "jsonl" ? "jsonl" : "markdown" });
          return;
        case "fork":
          if (session === null) return;
          runCommand("fork", arg === "" ? { session } : { session, atEntryId: arg });
          return;
        case "access":
          if (session === null || (arg !== "full" && arg !== "sandbox")) {
            setToast("用法：/access full|sandbox");
            return;
          }
          runCommand("setAccess", { session, accessMode: arg });
          return;
        case "approval":
          if (session === null || (arg !== "auto" && arg !== "ask")) {
            setToast("用法：/approval auto|ask");
            return;
          }
          runCommand("setAccess", { session, approvalMode: arg });
          return;
        case "login":
          if (session === null) return;
          runCommand("invoke", { session, command: "login", args: {} });
          return;
        default:
          setToast(`unknown command: /${name}`);
      }
    },
    [createSession, exit, runCommand, state.activeSessionId, state.viewId],
  );

  const handleSend = useCallback(
    (text: string, mode: "prompt" | "steer" | "follow_up") => {
      if (text.trim().startsWith("/")) {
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
        {help ? <HelpOverlay onClose={() => setHelp(false)} /> : null}
      </Box>
    );
  }

  return (
    <Box flexDirection="column">
      <StatusBar state={state} />
      <Transcript state={state} />
      {gate !== null && !help ? (
        <ApprovalCard
          gate={gate}
          isActive
          onDecision={(decision) => handleApproval(decision, gate.key)}
        />
      ) : null}
      {help ? (
        <HelpOverlay onClose={() => setHelp(false)} />
      ) : (
        <Composer
          busy={isBusy(state)}
          isActive={!help && gate === null}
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

function HelpOverlay({ onClose }: { onClose: () => void }) {
  return (
    <Box flexDirection="column" borderStyle="round" borderColor="cyan" paddingX={1}>
      <Text bold>帮助（Esc/? 关闭）</Text>
      <Text>Enter 发送 · Shift+Enter 换行 · Ctrl+G steer · Ctrl+C abort</Text>
      <Text>/new /sessions /model /effort /compact /rename /export /fork /access /approval /login /quit</Text>
      <Text>审批卡：y/Enter 允许 · n/Esc 拒绝</Text>
      <Text dimColor>按任意关闭键返回</Text>
    </Box>
  );
}
