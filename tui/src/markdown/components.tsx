import { Box, Text } from "ink";
import type { ReactNode } from "react";
import { highlightCode } from "./highlight.ts";
import { osc8Link } from "../osc.ts";
import { inlinePlainText, type MarkdownBlock, type MarkdownInline } from "./parse.ts";
import { TableBlock } from "./table.tsx";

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
          <Text key={key} color="cyan" backgroundColor="black">
            {part.text}
          </Text>
        );
      case "link": {
        const label = inlinePlainText(part.children);
        const linked = osc8Link(label, part.href);
        return (
          <Text key={key} color="blue" underline>
            {linked}
            {part.href !== "" ? <Text dimColor> ({part.href})</Text> : null}
          </Text>
        );
      }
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

function listMarker(block: Extract<MarkdownBlock, { type: "list" }>, itemIndex: number, item: { task: boolean; checked: boolean }): string {
  if (item.task) return item.checked ? "✓ " : "☐ ";
  if (block.ordered) return `${block.start + itemIndex}. `;
  return "• ";
}

export function renderMarkdownBlock(block: MarkdownBlock, key: string, maxWidth?: number): ReactNode {
  switch (block.type) {
    case "heading": {
      const prefix = `${"#".repeat(Math.min(6, Math.max(1, block.depth)))} `;
      return (
        <Text key={key} bold underline={block.depth === 1} color={block.depth === 1 ? "cyan" : undefined}>
          {prefix}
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
          <Text dimColor>
            {block.language !== "" ? block.language : "code"}
            {block.closed ? "" : " (streaming)"}
          </Text>
          <Text>{highlightCode(block.text, block.language)}</Text>
        </Box>
      );
    case "list":
      return (
        <Box key={key} flexDirection="column">
          {block.items.map((item, itemIndex) => (
            <Box key={`${key}-${itemIndex}`} flexDirection="column" paddingLeft={1}>
              {item.blocks.length === 0 ? (
                <Text>{listMarker(block, itemIndex, item)}</Text>
              ) : (
                item.blocks.map((child, childIndex) => (
                  <Box key={`${key}-${itemIndex}-${childIndex}`}>
                    <Text>{childIndex === 0 ? listMarker(block, itemIndex, item) : "  "}</Text>
                    {childIndex === 0 ? (
                      renderMarkdownBlock(child, `${key}-${itemIndex}-${childIndex}`, maxWidth)
                    ) : (
                      <Box flexDirection="column" paddingLeft={2}>
                        {renderMarkdownBlock(child, `${key}-${itemIndex}-${childIndex}`, maxWidth)}
                      </Box>
                    )}
                  </Box>
                ))
              )}
            </Box>
          ))}
        </Box>
      );
    case "blockquote":
      return (
        <Box key={key} flexDirection="column" paddingLeft={1}>
          {block.blocks.map((child, index) => (
            <Box key={`${key}-${index}`}>
              <Text dimColor>│ </Text>
              {renderMarkdownBlock(child, `${key}-${index}`, maxWidth)}
            </Box>
          ))}
        </Box>
      );
    case "hr":
      return (
        <Text key={key} dimColor>
          ───
        </Text>
      );
    case "table":
      return (
        <Box key={key} flexDirection="column">
          <TableBlock
            header={block.header}
            rows={block.rows}
            align={block.align}
            maxWidth={maxWidth}
          />
        </Box>
      );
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
        {blocks.map((block, index) => renderMarkdownBlock(block, `b-${index}`))}
      </>
    );
  }
  return (
    <Box flexDirection="column">
      {blocks.map((block, index) => renderMarkdownBlock(block, `b-${index}`))}
    </Box>
  );
}
