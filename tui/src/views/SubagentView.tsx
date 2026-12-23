// 子代理只读页签：展示 openView 子会话的转录（隐藏 composer/审批），Esc 返回父会话。
import { Box, Text, useInput } from "ink";
import type { SubagentTab, TuiState } from "../store.ts";
import { Transcript } from "./Transcript.tsx";

export interface SubagentViewProps {
  state: TuiState;
  tab: SubagentTab;
  isActive: boolean;
  onClose: () => void;
}

function subagentTaskLabel(state: TuiState, sessionId: string): string | null {
  for (const task of state.tasks) {
    if (task.name !== "subagent") continue;
    const checkpoint = task.checkpoint;
    if (typeof checkpoint === "object" && checkpoint !== null) {
      const record = checkpoint as Record<string, unknown>;
      if (record.childSessionId === sessionId) {
        const name = typeof record.name === "string" && record.name !== "" ? record.name : task.id;
        return `${name} (${task.status})`;
      }
    }
    const result = task.result;
    if (typeof result === "object" && result !== null) {
      const record = result as Record<string, unknown>;
      if (record.sessionId === sessionId) return task.id;
    }
  }
  return null;
}

export function SubagentView({ state, tab, isActive, onClose }: SubagentViewProps) {
  useInput(
    (input, key) => {
      if (key.escape || input === "q") onClose();
    },
    { isActive },
  );
  const viewState: TuiState = {
    ...state,
    screen: "transcript",
    activeSessionId: tab.sessionId,
    readOnly: true,
    viewId: tab.viewId,
    cursor: tab.cursor,
    entries: tab.entries,
    before: tab.before,
    docs: tab.docs,
    tasks: tab.tasks,
    wake: tab.wake,
    livePartial: tab.livePartial,
    pane: "transcript",
  };
  const label = subagentTaskLabel(state, tab.sessionId);
  return (
    <Box flexDirection="column">
      <Box borderStyle="round" borderColor="magenta" paddingX={1}>
        <Text bold color="magenta">
          子代理会话（只读）
        </Text>
        <Text> · {label ?? "subagent"} · {tab.sessionId}</Text>
        <Text dimColor> · Esc 返回</Text>
      </Box>
      <Transcript state={viewState} />
      <Text dimColor>只读页签 · 子代理会话不可输入 · Esc 返回父会话</Text>
    </Box>
  );
}
