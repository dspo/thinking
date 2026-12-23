import { Box, Text, useInput } from "ink";
import { useEffect, useState } from "react";
import type { SessionSummary, TuiState } from "../store.ts";

export interface SessionListProps {
  state: TuiState;
  isActive: boolean;
  onOpen: (sessionId: string) => void;
  onNew: () => void;
  onQuit: () => void;
}

export function SessionList({ state, isActive, onOpen, onNew, onQuit }: SessionListProps) {
  const [selected, setSelected] = useState(state.sessionIndex);
  const sessions: SessionSummary[] = state.sessions;

  useEffect(() => {
    setSelected((current) => Math.min(current, Math.max(0, sessions.length - 1)));
  }, [sessions.length]);

  useInput(
    (input, key) => {
      if (key.upArrow || input === "k") {
        setSelected((current) => Math.max(0, current - 1));
      } else if (key.downArrow || input === "j") {
        setSelected((current) => Math.min(Math.max(0, sessions.length - 1), current + 1));
      } else if (key.return) {
        const session = sessions[selected];
        if (session !== undefined) onOpen(session.sessionId);
      } else if (input === "n") {
        onNew();
      } else if (input === "q") {
        onQuit();
      }
    },
    { isActive },
  );

  return (
    <Box flexDirection="column">
      <Text bold>会话</Text>
      {sessions.length === 0 ? (
        <Text dimColor>暂无会话，按 n 新建（cwd: {state.sessions.length === 0 ? "." : ""}）</Text>
      ) : (
        sessions.map((session, index) => (
          <Text key={session.sessionId} color={index === selected ? "cyan" : undefined}>
            {index === selected ? "› " : "  "}
            {session.title !== "" ? session.title : "New session"} · {session.model || "no model"} ·{" "}
            {session.sessionId.slice(0, 8)}
          </Text>
        ))
      )}
      <Text dimColor>j/k 选择 · Enter 打开 · n 新建 · q 退出</Text>
    </Box>
  );
}
