import { Box, Text } from "ink";
import type { ReactNode } from "react";
import { highlightCode } from "./highlight.ts";
import { inlinePlainText, type MarkdownBlock, type MarkdownInline } from "./parse.ts";

function renderInline(parts: MarkdownInline[], prefix: string): ReactNode[] {
  return parts.map((part, index) => {
    const key = `${prefix}-${index}`;
    switch (part.type) {
      case "text":
        return <Text key={key}>{part.text}</Text>;
      case "strong":
        return (
          <Text key={key} bold>
            {renderInline(part.children, key)}
          </Text>
        );
      case "em":
        return (
          <Text key={key} italic>
            {renderInline(part.children, key)}
          </Text>
        );
      case "del":
        return (
          <Text key={key} strikethrough>
            {renderInline(part.children, key)}
          </Text>
        );
      case "codespan":
        return (
          <Text key={key} color="cyan">
            {part.text}
          </Text>
        );
      case "link":
        return (
          <Text key={key} color="blue" underline>
            {renderInline(part.children, key)}
            {part.href !== "" ? <Text dimColor> ({part.href})</Text> : null}
          </Text>
        );
      case "image":
        return (
          <Text key={key} dimColor>
            [image: {part.alt !== "" ? part.alt : part.href}]
          </Text>
        );
      case "br":
        return <Text key={key}>{"\n"}</Text>;
    }
  });
}

function cellsToWidths(rows: MarkdownInline[][][]): number[] {
  const widths: number[] = [];
  for (const row of rows) {
    row.forEach((cell, index) => {
      const length = inlinePlainText(cell).length;
      widths[index] = Math.max(widths[index] ?? 0, length);
    });
  }
  return widths;
}

function padCell(text: string, width: number, align: string | null | undefined): string {
  if (text.length >= width) return text;
  const space = width - text.length;
  if (align === "right") return " ".repeat(space) + text;
  if (align === "center") {
    const left = Math.floor(space / 2);
    return " ".repeat(left) + text + " ".repeat(space - left);
  }
  return text + " ".repeat(space);
}

function renderBlock(block: MarkdownBlock, key: string): ReactNode {
  switch (block.type) {
    case "heading": {
      return (
        <Text key={key} bold underline={block.depth === 1} color={block.depth === 1 ? "cyan" : undefined}>
          {renderInline(block.inline, key)}
        </Text>
      );
    }
    case "paragraph":
      return (
        <Text key={key} wrap="wrap">
          {renderInline(block.inline, key)}
        </Text>
      );
    case "code":
      return (
        <Box key={key} flexDirection="column" marginLeft={1}>
          <Text dimColor>{block.language !== "" ? block.language : "code"}{block.closed ? "" : " (streaming)"}</Text>
          <Text>{highlightCode(block.text, block.language)}</Text>
        </Box>
      );
    case "list":
      return (
        <Box key={key} flexDirection="column">
          {block.items.map((item, itemIndex) => {
            const marker = item.task
              ? item.checked
                ? "✓ "
                : "☐ "
              : block.ordered
                ? `${block.start + itemIndex}. `
                : "• ";
            return (
              <Box key={`${key}-${itemIndex}`} flexDirection="column" paddingLeft={1}>
                <Box>
                  <Text>{marker}</Text>
                  <MarkdownBlocks blocks={item.blocks} nested />
                </Box>
              </Box>
            );
          })}
        </Box>
      );
    case "blockquote":
      return (
        <Box key={key} flexDirection="column" paddingLeft={1}>
          <Text dimColor>│ </Text>
          <MarkdownBlocks blocks={block.blocks} nested />
        </Box>
      );
    case "hr":
      return <Text key={key} dimColor>───</Text>;
    case "table": {
      const widths = cellsToWidths([block.header, ...block.rows]);
      const line = (row: MarkdownInline[][], rowIndex: number): ReactNode => (
        <Text key={`${key}-r${rowIndex}`}>
          {row
            .map((cell, index) =>
              padCell(inlinePlainText(cell), widths[index] ?? 0, block.align[index]),
            )
            .join(" │ ")}
        </Text>
      );
      const border = `├─${widths.map((width) => "─".repeat(Math.max(1, width))).join("─┼─")}─┤`;
      const top = `┌─${widths.map((width) => "─".repeat(Math.max(1, width))).join("─┬─")}─┐`;
      const bottom = `└─${widths.map((width) => "─".repeat(Math.max(1, width))).join("─┴─")}─┘`;
      return (
        <Box key={key} flexDirection="column">
          <Text>{top}</Text>
          {line(block.header, -1)}
          <Text>{border}</Text>
          {block.rows.map((row, index) => line(row, index))}
          <Text>{bottom}</Text>
        </Box>
      );
    }
    case "html":
      return (
        <Text key={key} dimColor>
          {block.text}
        </Text>
      );
  }
}

export interface MarkdownBlocksProps {
  blocks: MarkdownBlock[];
  nested?: boolean;
}

export function MarkdownBlocks({ blocks, nested = false }: MarkdownBlocksProps) {
  if (nested) {
    return (
      <>
        {blocks.map((block, index) => renderBlock(block, `b-${index}`))}
      </>
    );
  }
  return (
    <Box flexDirection="column">
      {blocks.map((block, index) => renderBlock(block, `b-${index}`))}
    </Box>
  );
}
