import { Box, Static, Text } from "ink";
import type { ReactNode } from "react";
import { Markdown } from "./Markdown.tsx";
import { UncertainCard, isUncertainEntry } from "./UncertainCard.tsx";
import {
  livePartialText,
  livePartialThinking,
  type TuiState,
  type ViewEntry,
} from "../store.ts";

function messageContent(body: Record<string, unknown>): unknown {
  const message = body.message;
  if (typeof message === "object" && message !== null) {
    return (message as Record<string, unknown>).content;
  }
  return undefined;
}

function contentToText(content: unknown): string {
  if (typeof content === "string") return content;
  if (!Array.isArray(content)) return "";
  return content
    .map((block) => {
      if (typeof block === "object" && block !== null) {
        const record = block as Record<string, unknown>;
        if (record.type === "text" && typeof record.text === "string") return record.text;
        if (record.type === "thinking" && typeof record.thinking === "string") return record.thinking;
        if (record.type === "image") return `[image ${String(record.mimeType ?? "")}]`;
      }
      return "";
    })
    .filter((text) => text !== "")
    .join("\n");
}

function truncate(text: string, max = 400): string {
  return text.length > max ? `${text.slice(0, max)}…` : text;
}

function AssistantBlocks({ content }: { content: unknown }) {
  if (typeof content === "string") return <Markdown text={content} />;
  if (!Array.isArray(content)) return null;
  const blocks: ReactNode[] = [];
  content.forEach((raw, index) => {
    if (typeof raw !== "object" || raw === null) return;
    const block = raw as Record<string, unknown>;
    if (block.type === "text" && typeof block.text === "string") {
      blocks.push(
        <Box key={`text-${index}`} flexDirection="column">
          <Text color="green" bold>
            assistant
          </Text>
          <Markdown text={block.text} />
        </Box>,
      );
    } else if (block.type === "thinking" && typeof block.thinking === "string") {
      blocks.push(
        <Text key={`thinking-${index}`} dimColor>
          [thinking] {truncate(block.thinking, 300)}
        </Text>,
      );
    } else if (block.type === "tool_use") {
      const name = typeof block.name === "string" ? block.name : "tool";
      const input = JSON.stringify(block.input ?? {});
      blocks.push(
        <Box key={`tool-${index}`} flexDirection="column" borderStyle="round" borderColor="gray" paddingX={1}>
          <Text color="yellow">⚙ {name}</Text>
          <Text dimColor>{truncate(input ?? "", 240)}</Text>
        </Box>,
      );
    } else if (block.type === "redacted_thinking") {
      blocks.push(
        <Text key={`redacted-${index}`} dimColor>
          [redacted thinking]
        </Text>,
      );
    }
  });
  return <Box flexDirection="column">{blocks}</Box>;
}

function ToolResult({ entry }: { entry: ViewEntry }) {
  if (isUncertainEntry(entry)) return <UncertainCard entry={entry} />;
  const name = typeof entry.body.name === "string" ? entry.body.name : "tool_result";
  const toolUseId = typeof entry.body.toolUseId === "string" ? entry.body.toolUseId : "";
  const isError = entry.body.isError === true;
  const content = entry.body.content;
  const text = contentToText(content);
  return (
    <Box flexDirection="column" borderStyle="round" borderColor={isError ? "red" : "gray"} paddingX={1}>
      <Text color={isError ? "red" : "yellow"}>
        ↳ {name} {toolUseId !== "" ? `(${toolUseId})` : ""} {isError ? "error" : ""}
      </Text>
      <Text color={isError ? "red" : undefined}>{truncate(text, 600)}</Text>
    </Box>
  );
}

export function TranscriptEntry({ entry }: { entry: ViewEntry }) {
  if (entry.kind === "user") {
    const content = messageContent(entry.body);
    return (
      <Box flexDirection="column">
        <Text color="cyan" bold>
          you
        </Text>
        <Text>{contentToText(content)}</Text>
      </Box>
    );
  }
  if (entry.kind === "assistant") {
    return <AssistantBlocks content={messageContent(entry.body)} />;
  }
  if (entry.kind === "tool_result") {
    return <ToolResult entry={entry} />;
  }
  if (entry.kind === "compaction") {
    const summary = typeof entry.body.summary === "string" ? entry.body.summary : "";
    return (
      <Box flexDirection="column">
        <Text dimColor>── compressed ──</Text>
        <Text dimColor>{truncate(summary, 300)}</Text>
      </Box>
    );
  }
  if (entry.kind === "context_edit") {
    return (
      <Text dimColor>
        [context edit → {String(entry.body.target ?? "?")}
        {entry.body.omit === true ? " omit" : ""}]
      </Text>
    );
  }
  if (entry.kind === "custom") {
    const customType = typeof entry.body.customType === "string" ? entry.body.customType : "custom";
    if (customType.includes("uncertain")) {
      return <UncertainCard entry={entry} />;
    }
    return <Text dimColor>[custom: {customType}]</Text>;
  }
  if (entry.kind === "system") {
    return <Text dimColor>[system]</Text>;
  }
  if (entry.kind === "usage") {
    return <Text dimColor>[usage]</Text>;
  }
  if (entry.kind === "reset") {
    return <Text dimColor>[reset]</Text>;
  }
  return <Text dimColor>[{entry.kind}]</Text>;
}

export interface TranscriptProps {
  state: TuiState;
}

export function Transcript({ state }: TranscriptProps) {
  const partialText = livePartialText(state);
  const thinking = livePartialThinking(state);
  const toolOutputs: string[] = [];
  for (const partial of state.livePartial) {
    for (const [target, value] of Object.entries(partial.targets)) {
      if (target.startsWith("tools.") && target.endsWith(".output")) {
        toolOutputs.push(`${target.slice(6, -7)}: ${truncate(value, 200)}`);
      }
    }
  }
  return (
    <Box flexDirection="column">
      {state.before !== null ? <Text dimColor>↑ 加载更早（before {state.before}）</Text> : null}
      <Static items={state.entries}>
        {(entry) => <TranscriptEntry key={entry.id} entry={entry} />}
      </Static>
      {thinking !== "" ? (
        <Text dimColor>
          [thinking] {truncate(thinking, 500)}
        </Text>
      ) : null}
      {toolOutputs.map((line) => (
        <Text key={line} dimColor>
          ⚙ {line}
        </Text>
      ))}
      {partialText !== "" ? (
        <Box flexDirection="column">
          <Text color="green" bold>
            assistant
          </Text>
          <Markdown text={partialText} />
        </Box>
      ) : null}
      {state.entries.length === 0 && partialText === "" ? (
        <Text dimColor>（空会话，发送消息开始）</Text>
      ) : null}
    </Box>
  );
}
