import { Box, Text, useInput } from "ink";
import { useState } from "react";
import { applyCompletion, completeCommand } from "../commands.ts";

export interface ComposerProps {
  busy: boolean;
  isActive: boolean;
  disabled?: boolean;
  placeholder?: string;
  onSubmit: (text: string, mode: "prompt" | "steer" | "follow_up") => void;
  onAbort: () => void;
  onExit: () => void;
  onHelp?: () => void;
}

export function Composer({
  busy,
  isActive,
  disabled = false,
  placeholder = "输入消息…",
  onSubmit,
  onAbort,
  onExit,
  onHelp,
}: ComposerProps) {
  const [value, setValue] = useState("");
  const [history, setHistory] = useState<string[]>([]);
  const [historyIndex, setHistoryIndex] = useState(-1);
  const [completionIndex, setCompletionIndex] = useState(0);

  const candidates = disabled ? [] : completeCommand(value);

  useInput(
    (input, key) => {
      if (key.ctrl && input === "c") {
        if (busy) onAbort();
        else if (value === "") onExit();
        else setValue("");
        return;
      }
      if (key.ctrl && input === "g") {
        if (busy && value.trim() !== "") {
          onSubmit(value, "steer");
          setHistory((current) => [...current, value]);
          setHistoryIndex(-1);
          setValue("");
        }
        return;
      }
      if (key.tab) {
        if (candidates.length > 0) {
          const next = applyCompletion(value, completionIndex % candidates.length);
          setValue(next);
          setCompletionIndex((current) => current + 1);
        }
        return;
      }
      if (key.escape) {
        setValue("");
        setCompletionIndex(0);
        return;
      }
      if (key.upArrow) {
        if (history.length > 0) {
          const nextIndex = Math.min(history.length - 1, historyIndex + 1);
          setHistoryIndex(nextIndex);
          setValue(history[history.length - 1 - nextIndex] ?? "");
        }
        return;
      }
      if (key.downArrow) {
        if (historyIndex >= 0) {
          const nextIndex = historyIndex - 1;
          setHistoryIndex(nextIndex);
          setValue(nextIndex < 0 ? "" : history[history.length - 1 - nextIndex] ?? "");
        }
        return;
      }
      if (key.backspace || key.delete) {
        setValue((current) => (current.length > 0 ? current.slice(0, -1) : current));
        setCompletionIndex(0);
        return;
      }
      if (key.return) {
        if (key.shift) {
          setValue((current) => `${current}\n`);
          return;
        }
        const trimmed = value.trim();
        if (trimmed !== "") {
          onSubmit(value, busy ? "follow_up" : "prompt");
          setHistory((current) => [...current, value]);
          setHistoryIndex(-1);
          setValue("");
          setCompletionIndex(0);
        }
        return;
      }
      if (input === "?" && value === "" && onHelp !== undefined) {
        onHelp();
        return;
      }
      if (input !== "" && !key.ctrl && !key.meta && !key.upArrow && !key.downArrow && !key.tab) {
        setValue((current) => `${current}${input}`);
        setCompletionIndex(0);
      }
    },
    { isActive },
  );

  return (
    <Box flexDirection="column">
      {candidates.length > 0 ? (
        <Text dimColor>
          补全：{candidates.join(" ")}
          {candidates.length > 1 ? "（Tab 补全）" : "（Tab 接受）"}
        </Text>
      ) : null}
      <Box>
        <Text color={disabled ? "gray" : "cyan"}>{disabled ? "只读 › " : busy ? "排队 › " : "› "}</Text>
        <Text>{value === "" ? placeholder : value}</Text>
        <Text color="cyan">▌</Text>
      </Box>
      <Text dimColor>
        {disabled
          ? "只读视图"
          : busy
            ? "Enter 排队 follow_up · Ctrl+G steer · Ctrl+C abort"
            : "Enter 发送 · Shift+Enter 换行 · / 命令 · Tab 补全 · ? 帮助"}
      </Text>
    </Box>
  );
}
