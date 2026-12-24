// hashline 工具输出共用：切行、tag 头、编号行预览、截断提示与写回执。
// Read/Write 与 todo_read/todo_write 共用同一套格式，避免语义漂移。
export const MAX_READ_LINES = 2000;
export const MAX_READ_CHARS = 128 * 1024;

export function splitLines(text: string): string[] {
  if (text === "") return [];
  const lines = text.split("\n");
  if (text.endsWith("\n")) lines.pop();
  return lines;
}

export function asRecord(value: unknown): Record<string, unknown> {
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

export function stringField(args: Record<string, unknown>, key: string): string {
  return typeof args[key] === "string" ? (args[key] as string) : "";
}

export function numberField(
  args: Record<string, unknown>,
  key: string,
  fallback: number,
): number {
  const value = args[key];
  return typeof value === "number" && Number.isFinite(value) ? Math.floor(value) : fallback;
}

export function numberedHeader(displayPath: string, tag: string): string {
  return `[${displayPath}#${tag}]`;
}

export function writeReceipt(displayPath: string, tag: string, bytes: number): string {
  return `${numberedHeader(displayPath, tag)}\nwrote ${bytes} bytes`;
}

export function utf8ByteLength(text: string): number {
  let bytes = 0;
  for (let i = 0; i < text.length; i += 1) {
    const code = text.codePointAt(i) ?? 0;
    if (code > 0xffff) i += 1;
    bytes += code <= 0x7f ? 1 : code <= 0x7ff ? 2 : code <= 0xffff ? 3 : 4;
  }
  return bytes;
}

export interface NumberedReadPreview {
  output: string;
  lineNumbers: number[];
  shownCount: number;
  truncated: boolean;
}

/**
 * 共用编号行预览：lines 从 startLine（1 起始）开始对应真实文件行号；
 * 最多 maxLines 行且字符预算 maxChars；发生截断时附下一 offset 提示。
 */
export function buildNumberedRead(
  header: string,
  lines: string[],
  startLine: number,
  totalLines: number,
  maxLines = MAX_READ_LINES,
  maxChars = MAX_READ_CHARS,
): NumberedReadPreview {
  const shown: string[] = [];
  const lineNumbers: number[] = [];
  let chars = 0;
  let truncated = false;
  const lineCap = Math.max(1, Math.min(Math.floor(maxLines), MAX_READ_LINES));
  for (let index = 0; index < lines.length; index += 1) {
    if (shown.length >= lineCap) {
      truncated = true;
      break;
    }
    const line = lines[index] ?? "";
    if (chars + line.length + 1 > maxChars && shown.length > 0) {
      truncated = true;
      break;
    }
    const lineNo = startLine + index;
    shown.push(`${lineNo}:${line}`);
    lineNumbers.push(lineNo);
    chars += line.length + 1;
  }
  if (shown.length < lines.length) truncated = true;
  if (startLine - 1 + shown.length < totalLines) truncated = true;
  let output = header;
  if (shown.length > 0) output += `\n${shown.join("\n")}`;
  if (truncated) output += `\n[truncated: use offset=${startLine - 1 + shown.length} to continue]`;
  return { output, lineNumbers, shownCount: shown.length, truncated };
}
