import { Box, Text, useInput } from "ink";
import { useState } from "react";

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
          setValue("");
        }
        return;
      }
      if (key.escape) {
        setValue("");
        return;
      }
      if (key.backspace || key.delete) {
        setValue((current) => (current.length > 0 ? current.slice(0, -1) : current));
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
          setValue("");
        }
        return;
      }
      if (input === "?" && value === "" && onHelp !== undefined) {
        onHelp();
        return;
      }
      if (input !== "" && !key.ctrl && !key.meta && !key.tab && !key.upArrow && !key.downArrow) {
        setValue((current) => `${current}${input}`);
      }
    },
    { isActive },
  );

  return (
    <Box flexDirection="column">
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
            : "Enter 发送 · Shift+Enter 换行 · / 命令 · ? 帮助"}
      </Text>
    </Box>
  );
}
