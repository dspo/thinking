import { createElement } from "react";
import { MarkdownFull } from "../markdown/markdownFull.ts";

export interface MarkdownProps {
  text: string;
}

export function Markdown({ text }: MarkdownProps) {
  return createElement(MarkdownFull, { text });
}
