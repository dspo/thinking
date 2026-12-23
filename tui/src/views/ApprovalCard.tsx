import { Box, Text, useInput } from "ink";
import type { PendingGate } from "../store.ts";

export interface ApprovalCardProps {
  gate: PendingGate;
  isActive: boolean;
  onDecision: (decision: "allow" | "deny") => void;
}

function summarizeArgs(args: unknown): string {
  if (args === undefined) return "";
  const text = JSON.stringify(args) ?? "";
  return text.length > 240 ? `${text.slice(0, 240)}…` : text;
}

export function ApprovalCard({ gate, isActive, onDecision }: ApprovalCardProps) {
  useInput(
    (input, key) => {
      if (input === "y" || input === "Y" || key.return) onDecision("allow");
      else if (input === "n" || input === "N" || key.escape) onDecision("deny");
    },
    { isActive },
  );
  const shortKey = gate.key.length > 18 ? `${gate.key.slice(0, 18)}…` : gate.key;
  return (
    <Box flexDirection="column" borderStyle="round" borderColor="yellow" paddingX={1}>
      <Text bold color="yellow">
        审批请求：{gate.tool ?? "tool"}
      </Text>
      <Text dimColor>key {shortKey}</Text>
      <Text>{summarizeArgs(gate.args)}</Text>
      <Text>
        <Text color="green">y/Enter</Text> 允许 · <Text color="red">n/Esc</Text> 拒绝
      </Text>
    </Box>
  );
}
