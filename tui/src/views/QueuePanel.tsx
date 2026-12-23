// 队列面板：展示 inbox 文档中的排队/已投递输入与 busy 发送模式提示。
import { Box, Text } from "ink";
import { inboxItems, isBusy, type TuiState } from "../store.ts";

export interface QueuePanelProps {
  state: TuiState;
}

function kindLabel(kind: string): string {
  if (kind === "steer") return "⚡ steer";
  if (kind === "follow_up") return "↳ follow_up";
  if (kind === "prompt") return "✎ prompt";
  return kind;
}

function truncate(text: string, max = 120): string {
  return text.length > max ? `${text.slice(0, max)}…` : text;
}

export function QueuePanel({ state }: QueuePanelProps) {
  const items = inboxItems(state);
  const busy = isBusy(state);
  const queued = items.filter((item) => item.state === "queued");
  if (items.length === 0) return null;
  return (
    <Box flexDirection="column" borderStyle="round" borderColor="gray" paddingX={1}>
      <Text bold dimColor>
        队列 · {queued.length} 待处理 / {items.length}
      </Text>
      {items.slice(-6).map((item) => (
        <Text key={item.id} color={item.state === "queued" ? "yellow" : "gray"}>
          [{item.kind}:{item.state}] {truncate(item.content)}
        </Text>
      ))}
      <Text dimColor>{kindLabel("prompt")} · {kindLabel("steer")} · {kindLabel("follow_up")}</Text>
      {busy ? (
        <Text dimColor>发送模式：Enter follow_up · Ctrl+G steer · Ctrl+C abort</Text>
      ) : (
        <Text dimColor>空闲：Enter 发送 prompt</Text>
      )}
    </Box>
  );
}
