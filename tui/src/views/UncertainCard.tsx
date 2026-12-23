// effect_uncertain 卡：高亮不确定的 atMostOnce 结果，展示重试/跳过的模型决策语义。
import { Box, Text, useInput } from "ink";
import type { ViewEntry } from "../store.ts";

export function isUncertainEntry(entry: ViewEntry): boolean {
  if (entry.kind === "custom") {
    const customType = typeof entry.body.customType === "string" ? entry.body.customType : "";
    return customType.toLowerCase().includes("uncertain");
  }
  if (entry.kind !== "tool_result") return false;
  const content = entry.body.content;
  if (typeof content === "string" && content.includes("effect_uncertain")) return true;
  if (entry.body.uncertain === true) return true;
  const details = entry.body.details;
  if (typeof details === "object" && details !== null && !Array.isArray(details)) {
    return (details as Record<string, unknown>).uncertain === true;
  }
  return false;
}

export interface UncertainCardProps {
  entry: ViewEntry;
  isActive?: boolean;
  onRetry?: () => void;
  onSkip?: () => void;
}

export function UncertainCard({
  entry,
  isActive = false,
  onRetry,
  onSkip,
}: UncertainCardProps) {
  useInput(
    (input, key) => {
      if (input === "r") onRetry?.();
      else if (input === "s" || key.return) onSkip?.();
    },
    { isActive },
  );
  const toolUseId = typeof entry.body.toolUseId === "string" ? entry.body.toolUseId : "";
  const customType = typeof entry.body.customType === "string" ? entry.body.customType : "";
  return (
    <Box flexDirection="column" borderStyle="round" borderColor="yellow" paddingX={1}>
      <Text bold color="yellow">
        effect_uncertain{toolUseId !== "" ? ` · ${toolUseId}` : customType !== "" ? ` · ${customType}` : ""}
      </Text>
      <Text>该 atMostOnce 效应结果不确定（可能已执行，不自动重试）。</Text>
      <Text dimColor>r 重试 · s 跳过（交给模型/用户决策；onUncertain:"ask" 时仅高亮展示）</Text>
    </Box>
  );
}
