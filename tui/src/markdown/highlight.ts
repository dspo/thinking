// 代码高亮：cli-highlight（highlight.js），未知语言按纯文本降级。
import { highlight, supportsLanguage, type Theme } from "cli-highlight";

function color(code: string, ansi: number): string {
  return `\u001B[${ansi}m${code}\u001B[0m`;
}

// 显式主题保证非 TTY（测试/管道）下仍输出 ANSI 转义，且与终端颜色一致。
const TUI_THEME: Theme = {
  keyword: (code) => color(code, 34),
  built_in: (code) => color(code, 36),
  type: (code) => color(code, 36),
  literal: (code) => color(code, 34),
  number: (code) => color(code, 32),
  regexp: (code) => color(code, 31),
  string: (code) => color(code, 31),
  comment: (code) => color(code, 90),
  doctag: (code) => color(code, 90),
  class: (code) => color(code, 34),
  function: (code) => color(code, 33),
  title: (code) => color(code, 33),
  addition: (code) => color(code, 32),
  deletion: (code) => color(code, 31),
  meta: (code) => color(code, 36),
};

export function highlightCode(code: string, language: string): string {
  const lang = language.trim().split(/\s+/)[0] ?? "";
  if (lang === "" || !supportsLanguage(lang)) return code;
  try {
    return highlight(code, { language: lang, ignoreIllegals: true, theme: TUI_THEME });
  } catch {
    return code;
  }
}
