// AGENTS*.md 项目上下文发现、32KiB UTF-8 截断与格式（extensions.md §2.9）。
import { PROJECT_INSTRUCTIONS_PREAMBLE_LINE } from "./sections.ts";

export const MAX_PROJECT_FILE_BYTES = 32768;
export const TRUNCATED_NOTICE = "\n[truncated: this file exceeds the 32768 byte display cap]";

export interface ProjectFile {
  path: string;
  content: string;
}

function utf8LengthCodePoint(codePoint: number): number {
  if (codePoint <= 0x7f) return 1;
  if (codePoint <= 0x7ff) return 2;
  if (codePoint <= 0xffff) return 3;
  return 4;
}

export function utf8ByteLength(text: string): number {
  let bytes = 0;
  for (let i = 0; i < text.length; i += 1) {
    const code = text.codePointAt(i) ?? 0;
    if (code > 0xffff) i += 1;
    bytes += utf8LengthCodePoint(code);
  }
  return bytes;
}

export function truncateUtf8Bytes(text: string, maxBytes: number): { text: string; truncated: boolean } {
  if (utf8ByteLength(text) <= maxBytes) return { text, truncated: false };
  let bytes = 0;
  let end = 0;
  while (end < text.length) {
    const code = text.codePointAt(end) ?? 0;
    const width = code > 0xffff ? 2 : 1;
    const size = utf8LengthCodePoint(code);
    if (bytes + size > maxBytes) break;
    bytes += size;
    end += width;
  }
  return { text: text.slice(0, end) + TRUNCATED_NOTICE, truncated: true };
}

function compareBytes(a: string, b: string): number {
  if (a === b) return 0;
  let i = 0;
  let j = 0;
  while (i < a.length && j < b.length) {
    const ca = a.codePointAt(i) ?? 0;
    const cb = b.codePointAt(j) ?? 0;
    if (ca !== cb) return ca < cb ? -1 : 1;
    i += ca > 0xffff ? 2 : 1;
    j += cb > 0xffff ? 2 : 1;
  }
  return a.length - b.length;
}

function metaOf(ctx: StepCtx): Record<string, unknown> {
  const session = (ctx.session ?? {}) as { docs?: Record<string, { value?: unknown } | unknown> };
  const envelope = session.docs?.meta;
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as { value?: unknown }).value
      : envelope;
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

export function discoverProjectFiles(ctx: StepCtx): ProjectFile[] {
  const meta = metaOf(ctx);
  const roots: string[] = [];
  if (typeof meta.cwd === "string" && meta.cwd !== "") roots.push(meta.cwd);
  if (Array.isArray(meta.projectDirs)) {
    for (const dir of meta.projectDirs) {
      if (typeof dir === "string" && dir !== "" && !roots.includes(dir)) roots.push(dir);
    }
  }
  const paths = new Set<string>();
  for (const root of roots) {
    const entries = ctx.listDir(root);
    for (const entry of entries) {
      if (entry.isDir) continue;
      if (!entry.name.startsWith("AGENTS") || !entry.name.endsWith(".md")) continue;
      const path = root.endsWith("/") ? `${root}${entry.name}` : `${root}/${entry.name}`;
      paths.add(path);
    }
  }
  const sorted = Array.from(paths).sort(compareBytes);
  const files: ProjectFile[] = [];
  for (const path of sorted) {
    const content = ctx.readTextFile(path);
    if (content === null) continue;
    const truncated = truncateUtf8Bytes(content, MAX_PROJECT_FILE_BYTES);
    files.push({ path, content: truncated.text });
  }
  return files;
}

export function formatProjectContextSection(files: ProjectFile[]): string | undefined {
  if (files.length === 0) return undefined;
  const blocks = files.map(
    (file) => `<project_instructions path="${file.path}">\n${file.content}\n</project_instructions>`,
  );
  return `# Project instructions\n\n${PROJECT_INSTRUCTIONS_PREAMBLE_LINE}\n\n${blocks.join("\n\n")}`;
}

export function formatProjectReinjection(files: ProjectFile[]): string | undefined {
  if (files.length === 0) return undefined;
  const blocks = files.map(
    (file) => `<project_instructions path="${file.path}">\n${file.content}\n</project_instructions>`,
  );
  return `<harness type="project_instructions">\nThe conversation was just compacted; the project instructions below still apply — re-read them here.\n\n${blocks.join("\n\n")}\n</harness>`;
}
