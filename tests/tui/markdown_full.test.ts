import { describe, expect, test } from "bun:test";
import { createElement } from "react";
import { renderToString } from "ink";
import { parseMarkdown } from "../../tui/src/markdown/parse.ts";
import { MarkdownFull } from "../../tui/src/markdown/markdownFull.ts";
import {
  StreamMarkdownController,
  splitStableBlocks,
  stableBlockSignature,
} from "../../tui/src/markdown/markdownFull.ts";
import {
  TableBlock,
  computeColumnWidths,
  renderTableLines,
  truncateCellText,
} from "../../tui/src/markdown/table.tsx";
import { osc8Link, stripOsc } from "../../tui/src/osc.ts";

function stripAnsi(text: string): string {
  return stripOsc(text.replace(/\u001B\[[0-9;?]*[ -/]*[@-~]/g, ""));
}

describe("tui markdown table", () => {
  test("超宽列截断、对齐与边框渲染", () => {
    expect(truncateCellText("abcdef", 4)).toBe("abc…");
    expect(truncateCellText("ab", 4)).toBe("ab");
    expect(truncateCellText("abc", 1)).toBe("…");
    const blocks = parseMarkdown(
      ["| name | value |", "| :- | -: |", "| alpha | 1234567890 |"].join("\n"),
    );
    const table = blocks[0];
    expect(table?.type).toBe("table");
    if (table?.type !== "table") return;
    const widths = computeColumnWidths(table.header, table.rows, 18);
    expect(widths).toEqual([5, 6]);
    const lines = renderTableLines(table.header, table.rows, table.align, 18);
    expect(lines[0]).toBe("┌───────┬────────┐");
    expect(lines[1]).toBe("│ name  │  value │");
    expect(lines[2]).toBe("├───────┼────────┤");
    expect(lines[3]).toBe("│ alpha │ 12345… │");
    expect(lines[3]?.length).toBeLessThanOrEqual(18);
    const natural = computeColumnWidths(table.header, table.rows, 80);
    expect(natural).toEqual([5, 10]);
    const narrow = computeColumnWidths(table.header, table.rows, 14);
    expect(narrow).toEqual([3, 4]);
    const snap = stripAnsi(
      renderToString(
        createElement(TableBlock, { header: table.header, rows: table.rows, align: table.align }),
        { columns: 80 },
      ),
    );
    expect(snap).toContain("name");
    expect(snap).toContain("alpha");
    expect(snap).toContain("1234567890");
  });
});

describe("tui markdown full streaming", () => {
  test("splitStableBlocks 稳定块/尾块与未闭合围栏", () => {
    const partial = "Intro\n\nparagraph still typ";
    const partialBlocks = parseMarkdown(partial);
    const splitPartial = splitStableBlocks(partialBlocks, partial);
    expect(splitPartial.stable).toHaveLength(1);
    expect(splitPartial.tail).toHaveLength(1);
    expect(splitPartial.tail[0]?.type).toBe("paragraph");

    const ended = "## Head\n\ncomplete paragraph\n";
    const endedSplit = splitStableBlocks(parseMarkdown(ended), ended);
    expect(endedSplit.stable).toHaveLength(2);
    expect(endedSplit.tail).toHaveLength(0);
    expect(endedSplit.openFence).toBe(false);

    const open = "```ts\nconst a = 1;";
    const openBlocks = parseMarkdown(open);
    const openSplit = splitStableBlocks(openBlocks, open);
    expect(openSplit.openFence).toBe(true);
    expect(openSplit.tail).toHaveLength(1);
    expect(openSplit.tail[0]?.type).toBe("code");
  });

  test("StreamMarkdownController 尾部节流与 flush", () => {
    const controller = new StreamMarkdownController({ throttleMs: 50 });
    const first = controller.update("hello", 1000);
    expect(first.parsedText).toBe("hello");
    expect(first.parsedAt).toBe(1000);
    expect(first.dirty).toBe(false);

    const throttled = controller.update("hello world", 1010);
    expect(throttled.parsedText).toBe("hello");
    expect(throttled.dirty).toBe(true);
    expect(throttled.parsedAt).toBe(1000);

    const next = controller.update("hello world again", 1060);
    expect(next.parsedText).toBe("hello world again");
    expect(next.dirty).toBe(false);

    const flushed = controller.flush("done\n\n", 1061);
    expect(flushed.parsedText).toBe("done\n\n");
    expect(flushed.tail).toHaveLength(0);
  });

  test("MarkdownFull 全部件渲染快照与稳定块签名", () => {
    const text = [
      "# 标题",
      "",
      "段落含 **粗体** *斜体* ~~删除线~~ `行内代码` 与 [链接](https://example.com)",
      "",
      "> 引用文本",
      "",
      "- 第一项",
      "  - 嵌套项",
      "- [x] 完成",
      "- [ ] 待办",
      "",
      "---",
      "",
      "| 键 | 值 |",
      "| :- | -: |",
      "| a | 1 |",
      "",
      "```js",
      "const a = 1;",
      "```",
      "",
      "```python",
      "print('open)",
    ].join("\n");
    const blocks = parseMarkdown(text);
    expect(stableBlockSignature(blocks[0])).toBe(stableBlockSignature(blocks[0]));
    expect(stableBlockSignature(blocks[0])).not.toBe(stableBlockSignature(blocks[1] ?? blocks[0]));

    const output = stripAnsi(
      renderToString(createElement(MarkdownFull, { text }), { columns: 100 }),
    );
    expect(output).toContain("标题");
    expect(output).toContain("粗体");
    expect(output).toContain("删除线");
    expect(output).toContain("引用文本");
    expect(output).toContain("第一项");
    expect(output).toContain("嵌套项");
    expect(output).toContain("✓ 完成");
    expect(output).toContain("☐ 待办");
    expect(output).toContain("───");
    expect(output).toContain("键");
    expect(output).toContain("const a = 1;");
    expect(output).toContain("python (streaming)");
    expect(output).toContain("print");
    const again = stripAnsi(
      renderToString(createElement(MarkdownFull, { text }), { columns: 100 }),
    );
    expect(output).toBe(again);
  });

  test("OSC 8 链接包裹标签且可剥离", () => {
    const wrapped = osc8Link("label", "https://example.com/a");
    expect(wrapped).toContain("\u001b]8;;https://example.com/a\u0007");
    expect(stripOsc(wrapped)).toBe("label");
  });
});
