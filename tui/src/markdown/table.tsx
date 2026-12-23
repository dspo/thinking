// Markdown 表格：列宽计算、超宽截断与边框对齐（纯函数 + Ink 组件）。
import { Box, Text } from "ink";
import type { ReactNode } from "react";
import { inlinePlainText, type MarkdownInline } from "./parse.ts";

export type TableAlign = "left" | "center" | "right" | null;

export function truncateCellText(text: string, width: number): string {
  if (width <= 0) return "";
  if (text.length <= width) return text;
  if (width === 1) return "…";
  return `${text.slice(0, width - 1)}…`;
}

export function padCellText(text: string, width: number, align?: string | null): string {
  const clipped = truncateCellText(text, width);
  const space = Math.max(0, width - clipped.length);
  if (space === 0) return clipped;
  if (align === "right") return " ".repeat(space) + clipped;
  if (align === "center") {
    const left = Math.floor(space / 2);
    return " ".repeat(left) + clipped + " ".repeat(space - left);
  }
  return clipped + " ".repeat(space);
}

/** 按内容计算自然列宽；给定 maxWidth 时压缩最宽列并允许截断。 */
export function computeColumnWidths(
  header: MarkdownInline[][],
  rows: MarkdownInline[][][],
  maxWidth?: number,
): number[] {
  const widths: number[] = [];
  const allRows = [header, ...rows];
  for (const row of allRows) {
    row.forEach((cell, index) => {
      const length = Math.max(1, inlinePlainText(cell).length);
      widths[index] = Math.max(widths[index] ?? 0, length);
    });
  }
  const columns = widths.length;
  if (maxWidth === undefined || columns === 0) return widths;
  const minTotal = widths.reduce((sum, width) => sum + 1, 0) + columns * 3 + 1;
  let total = widths.reduce((sum, width) => sum + width, 0) + columns * 3 + 1;
  // 先保证不会低于最小边框宽度；再逐列压缩最宽列。
  let budget = Math.max(minTotal, maxWidth);
  while (total > budget) {
    let widest = -1;
    let widestValue = 1;
    for (let index = 0; index < widths.length; index += 1) {
      const width = widths[index] ?? 1;
      if (width > widestValue) {
        widest = index;
        widestValue = width;
      }
    }
    if (widest < 0) break;
    widths[widest] = (widths[widest] ?? 1) - 1;
    total -= 1;
  }
  void minTotal;
  void budget;
  return widths;
}

function border(widths: number[], left: string, middle: string, right: string): string {
  return left + widths.map((width) => "─".repeat(Math.max(1, width) + 2)).join(middle) + right;
}

function formatRow(
  row: MarkdownInline[][],
  widths: number[],
  align: (string | null | undefined)[],
): string {
  const cells = widths.map((width, index) => {
    const text = row[index] !== undefined ? inlinePlainText(row[index]) : "";
    return ` ${padCellText(text, width, align[index])} `;
  });
  return `│${cells.join("│")}│`;
}

export function renderTableLines(
  header: MarkdownInline[][],
  rows: MarkdownInline[][][],
  align: (string | null | undefined)[] = [],
  maxWidth?: number,
): string[] {
  const widths = computeColumnWidths(header, rows, maxWidth);
  if (widths.length === 0) return [];
  const lines = [
    border(widths, "┌", "┬", "┐"),
    formatRow(header, widths, align),
    border(widths, "├", "┼", "┤"),
    ...rows.map((row) => formatRow(row, widths, align)),
    border(widths, "└", "┴", "┘"),
  ];
  return lines;
}

export interface TableBlockProps {
  header: MarkdownInline[][];
  rows: MarkdownInline[][][];
  align?: (string | null)[];
  maxWidth?: number;
}

export function TableBlock({
  header,
  rows,
  align = [],
  maxWidth,
}: TableBlockProps): ReactNode {
  const lines = renderTableLines(header, rows, align, maxWidth);
  return (
    <Box flexDirection="column">
      {lines.map((line, index) => (
        <Text key={`row-${index}`}>{line}</Text>
      ))}
    </Box>
  );
}
