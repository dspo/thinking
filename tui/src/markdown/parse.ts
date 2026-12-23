// Markdown token → 规范化块模型（marked.lexer，支持 GFM 与未闭合围栏）。
import { marked } from "marked";

export type MarkdownInline =
  | { type: "text"; text: string }
  | { type: "strong"; children: MarkdownInline[] }
  | { type: "em"; children: MarkdownInline[] }
  | { type: "del"; children: MarkdownInline[] }
  | { type: "codespan"; text: string }
  | { type: "link"; href: string; children: MarkdownInline[] }
  | { type: "image"; href: string; alt: string }
  | { type: "br" };

export type MarkdownBlock =
  | { type: "heading"; depth: number; inline: MarkdownInline[] }
  | { type: "paragraph"; inline: MarkdownInline[] }
  | { type: "code"; language: string; text: string; closed: boolean }
  | {
      type: "list";
      ordered: boolean;
      start: number;
      items: { blocks: MarkdownBlock[]; task: boolean; checked: boolean }[];
    }
  | { type: "blockquote"; blocks: MarkdownBlock[] }
  | { type: "hr" }
  | {
      type: "table";
      align: (string | null)[];
      header: MarkdownInline[][];
      rows: MarkdownInline[][][];
    }
  | { type: "html"; text: string };

interface RawToken {
  type: string;
  raw?: string;
  text?: string;
  tokens?: RawToken[];
  depth?: number;
  lang?: string;
  ordered?: boolean;
  start?: number | string;
  items?: RawToken[];
  task?: boolean;
  checked?: boolean;
  header?: RawToken[];
  rows?: RawToken[][];
  align?: (string | null)[];
  href?: string;
  title?: string | null;
}

function rawInline(tokens: RawToken[] | undefined, fallback: string): MarkdownInline[] {
  if (tokens === undefined || tokens.length === 0) {
    return fallback === "" ? [] : [{ type: "text", text: fallback }];
  }
  const out: MarkdownInline[] = [];
  for (const token of tokens) {
    if (token.type === "strong") {
      out.push({ type: "strong", children: rawInline(token.tokens, token.text ?? "") });
    } else if (token.type === "em") {
      out.push({ type: "em", children: rawInline(token.tokens, token.text ?? "") });
    } else if (token.type === "del") {
      out.push({ type: "del", children: rawInline(token.tokens, token.text ?? "") });
    } else if (token.type === "codespan") {
      out.push({ type: "codespan", text: token.text ?? "" });
    } else if (token.type === "link") {
      out.push({
        type: "link",
        href: token.href ?? "",
        children: rawInline(token.tokens, token.text ?? token.href ?? ""),
      });
    } else if (token.type === "image") {
      out.push({ type: "image", href: token.href ?? "", alt: token.text ?? "" });
    } else if (token.type === "br") {
      out.push({ type: "br" });
    } else if (token.type === "escape" || token.type === "text" || token.type === "html") {
      if (token.tokens !== undefined && token.tokens.length > 0) {
        out.push(...rawInline(token.tokens, ""));
      } else {
        out.push({ type: "text", text: token.text ?? token.raw ?? "" });
      }
    } else if (token.type === "checkbox") {
      // 任务列表复选框由 list item 的 task/checked 渲染，正文中不重复输出。
    } else {
      out.push({ type: "text", text: token.text ?? token.raw ?? "" });
    }
  }
  return out;
}

function isClosedFence(raw: string): boolean {
  const trimmed = raw.trimEnd();
  const lines = trimmed.split("\n");
  if (lines.length < 2) return false;
  const opening = /^(`{3,}|~{3,})/.exec(lines[0].trimStart());
  if (opening === null) return true;
  const marker = opening[1][0];
  const minLength = opening[1].length;
  const last = lines[lines.length - 1].trim();
  if (last === "" || last[0] !== marker) return false;
  return last.length >= minLength && /^(`+|~+)$/.test(last);
}

function rawBlocks(tokens: RawToken[] | undefined): MarkdownBlock[] {
  if (tokens === undefined) return [];
  const blocks: MarkdownBlock[] = [];
  for (const token of tokens) {
    switch (token.type) {
      case "heading":
        blocks.push({
          type: "heading",
          depth: typeof token.depth === "number" ? token.depth : 1,
          inline: rawInline(token.tokens, token.text ?? ""),
        });
        break;
      case "paragraph":
        blocks.push({ type: "paragraph", inline: rawInline(token.tokens, token.text ?? "") });
        break;
      case "text": {
        const inline = rawInline(token.tokens, token.text ?? "");
        if (inline.length > 0) blocks.push({ type: "paragraph", inline });
        break;
      }
      case "code": {
        const lang = (token.lang ?? "").trim().split(/\s+/)[0] ?? "";
        const raw = token.raw ?? "";
        const fenced = /^\s*(`{3,}|~{3,})/.test(raw);
        blocks.push({
          type: "code",
          language: lang,
          text: token.text ?? "",
          closed: !fenced || isClosedFence(raw),
        });
        break;
      }
      case "list": {
        const items: { blocks: MarkdownBlock[]; task: boolean; checked: boolean }[] = [];
        for (const item of token.items ?? []) {
          items.push({
            blocks: rawBlocks(item.tokens),
            task: item.task === true,
            checked: item.checked === true,
          });
        }
        blocks.push({
          type: "list",
          ordered: token.ordered === true,
          start: typeof token.start === "number" ? token.start : 1,
          items,
        });
        break;
      }
      case "blockquote":
        blocks.push({ type: "blockquote", blocks: rawBlocks(token.tokens) });
        break;
      case "hr":
        blocks.push({ type: "hr" });
        break;
      case "table": {
        const cell = (raw: RawToken): MarkdownInline[] => rawInline(raw.tokens, raw.text ?? "");
        blocks.push({
          type: "table",
          align: Array.isArray(token.align) ? token.align : [],
          header: (token.header ?? []).map(cell),
          rows: (token.rows ?? []).map((row) => row.map(cell)),
        });
        break;
      }
      case "html":
        blocks.push({ type: "html", text: token.text ?? token.raw ?? "" });
        break;
      case "space":
      case "def":
      case "checkbox":
        break;
      default: {
        const inline = rawInline(token.tokens, token.text ?? token.raw ?? "");
        if (inline.length > 0) blocks.push({ type: "paragraph", inline });
      }
    }
  }
  return blocks;
}

export function parseMarkdown(text: string): MarkdownBlock[] {
  if (text.trim() === "") return [];
  const tokens = marked.lexer(text, { gfm: true });
  return rawBlocks(tokens as unknown as RawToken[]);
}

export function inlinePlainText(inline: MarkdownInline[]): string {
  let out = "";
  for (const part of inline) {
    if (part.type === "text" || part.type === "codespan") out += part.text;
    else if (part.type === "br") out += "\n";
    else if (part.type === "image") out += part.alt;
    else out += inlinePlainText(part.children);
  }
  return out;
}

export function blockPlainText(block: MarkdownBlock): string {
  switch (block.type) {
    case "heading":
    case "paragraph":
      return inlinePlainText(block.inline);
    case "code":
      return block.text;
    case "list":
      return block.items
        .map((item) => item.blocks.map(blockPlainText).join("\n"))
        .join("\n");
    case "blockquote":
      return block.blocks.map(blockPlainText).join("\n");
    case "table":
      return [block.header, ...block.rows]
        .map((row) => row.map(inlinePlainText).join("\t"))
        .join("\n");
    case "hr":
      return "───";
    case "html":
      return block.text;
  }
}
