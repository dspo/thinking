import { describe, expect, test } from "bun:test";
import { createElement } from "react";
import { renderToString } from "ink";
import { parseMarkdown, inlinePlainText } from "../../tui/src/markdown/parse.ts";
import { MarkdownBlocks } from "../../tui/src/markdown/components.tsx";
import { highlightCode } from "../../tui/src/markdown/highlight.ts";

// 去掉 ANSI 颜色/控制序列，便于对组件渲染结果做稳定文本快照。
function stripAnsi(text: string): string {
  return text.replace(/\u001B\[[0-9;?]*[ -/]*[@-~]/g, "");
}

describe("tui markdown parse", () => {
  test("标题/段落/强调/代码/链接 → 规范块模型", () => {
    const blocks = parseMarkdown(
      "# Title\n\nHello **bold** *em* ~~del~~ `code` [link](https://example.com)  \nline2\n",
    );
    expect(blocks[0]).toEqual({
      type: "heading",
      depth: 1,
      inline: [{ type: "text", text: "Title" }],
    });
    const paragraph = blocks[1];
    expect(paragraph?.type).toBe("paragraph");
    if (paragraph?.type === "paragraph") {
      const texts = paragraph.inline.map((part) => {
        if (part.type === "text") return part.text;
        if (part.type === "strong") return `**${inlinePlainText(part.children)}**`;
        if (part.type === "em") return `*${inlinePlainText(part.children)}*`;
        if (part.type === "del") return `~~${inlinePlainText(part.children)}~~`;
        if (part.type === "codespan") return `\`${part.text}\``;
        if (part.type === "link") return `[${inlinePlainText(part.children)}](${part.href})`;
        return part.type;
      });
      expect(texts.join("")).toContain("Hello **bold** *em* ~~del~~ `code` [link](https://example.com)");
    }
  });

  test("嵌套列表、任务列表、引用、分隔线、表格", () => {
    const blocks = parseMarkdown(
      [
        "- one",
        "  - nested",
        "- [x] done",
        "- [ ] todo",
        "",
        "> quoted **text**",
        "",
        "---",
        "",
        "| a | b |",
        "| :- | -: |",
        "| 1 | 2 |",
      ].join("\n"),
    );
    const list = blocks.find((block) => block.type === "list");
    expect(list?.type).toBe("list");
    if (list?.type === "list") {
      expect(list.ordered).toBe(false);
      expect(list.items).toHaveLength(3);
      expect(list.items[0]?.blocks[1]?.type).toBe("list");
      expect(list.items[1]?.task).toBe(true);
      expect(list.items[1]?.checked).toBe(true);
      expect(list.items[2]?.checked).toBe(false);
    }
    const quote = blocks.find((block) => block.type === "blockquote");
    expect(quote?.type).toBe("blockquote");
    if (quote?.type === "blockquote") {
      expect(quote.blocks[0]?.type).toBe("paragraph");
      if (quote.blocks[0]?.type === "paragraph") {
        expect(inlinePlainText(quote.blocks[0].inline)).toBe("quoted text");
      }
    }
    expect(blocks.some((block) => block.type === "hr")).toBe(true);
    const table = blocks.find((block) => block.type === "table");
    expect(table?.type).toBe("table");
    if (table?.type === "table") {
      expect(table.align).toEqual(["left", "right"]);
      expect(table.header.map((cell) => inlinePlainText(cell))).toEqual(["a", "b"]);
      expect(table.rows[0]?.map((cell) => inlinePlainText(cell))).toEqual(["1", "2"]);
    }
  });

  test("围栏代码识别语言与未闭合围栏", () => {
    const closed = parseMarkdown("```ts\nconst x = 1;\n```");
    expect(closed).toEqual([
      { type: "code", language: "ts", text: "const x = 1;", closed: true },
    ]);
    const open = parseMarkdown("```ts\nconst x = 1;");
    expect(open).toEqual([
      { type: "code", language: "ts", text: "const x = 1;", closed: false },
    ]);
  });
});

describe("tui markdown components snapshot", () => {
  test("MarkdownBlocks 渲染标题/列表/表格/代码块为稳定文本", () => {
    const blocks = parseMarkdown(
      [
        "# Heading",
        "",
        "Paragraph with **bold** and `code`.",
        "",
        "- item",
        "- [x] done",
        "",
        "| k | v |",
        "| - | - |",
        "| x | y |",
        "",
        "```js",
        "const a = 1;",
        "```",
      ].join("\n"),
    );
    const output = stripAnsi(renderToString(createElement(MarkdownBlocks, { blocks }), { columns: 80 }));
    expect(output).toContain("Heading");
    expect(output).toContain("Paragraph with");
    expect(output).toContain("bold");
    expect(output).toContain("• item");
    expect(output).toContain("✓ done");
    expect(output).toContain("k");
    expect(output).toContain("v");
    expect(output).toContain("const a = 1;");
    const again = stripAnsi(renderToString(createElement(MarkdownBlocks, { blocks }), { columns: 80 }));
    expect(output).toBe(again);
  });

  test("未闭合围栏流式渲染仍显示代码内容与 streaming 标记", () => {
    const blocks = parseMarkdown("Intro\n\n```python\nprint('hi')");
    const output = stripAnsi(renderToString(createElement(MarkdownBlocks, { blocks }), { columns: 80 }));
    expect(output).toContain("Intro");
    expect(output).toContain("python (streaming)");
    expect(output).toContain("print");
    expect(output).toContain("hi");
  });

  test("highlightCode 已知语言输出 ANSI，未知语言原样降级", () => {
    const highlighted = highlightCode("const x = 1;", "js");
    expect(highlighted).toContain("\u001B[");
    expect(stripAnsi(highlighted)).toContain("const x = 1;");
    expect(highlightCode("plain text", "not-a-real-language")).toBe("plain text");
    expect(highlightCode("plain text", "")).toBe("plain text");
  });
});
