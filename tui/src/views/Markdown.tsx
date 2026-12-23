import { createElement, useMemo } from "react";
import { parseMarkdown } from "../markdown/parse.ts";
import { MarkdownBlocks } from "../markdown/components.tsx";

export interface MarkdownProps {
  text: string;
}

export function Markdown({ text }: MarkdownProps) {
  const blocks = useMemo(() => parseMarkdown(text), [text]);
  return createElement(MarkdownBlocks, { blocks });
}
