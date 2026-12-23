import { runBash } from "./bash.ts";
import { readImage } from "./image.ts";
import { docValue, loadTextfile, registerAuthored, registerEdit, registerRead } from "./textfile_state.ts";
import { readTodo, TODO_PATH, writeTodo } from "./todo.ts";

const MAX_READ_LINES = 2000;
const MAX_READ_CHARS = 128 * 1024;
const MAX_GREP_LINE = 512;
const GREP_SKIP_BYTES = 512 * 1024;
const GREP_DEFAULT_LIMIT = 100;
const GLOB_LIMIT = 1000;
const WALK_LIMIT = 20000;

function asRecord(value: unknown): Record<string, unknown> {
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

function stringField(args: Record<string, unknown>, key: string): string {
  return typeof args[key] === "string" ? (args[key] as string) : "";
}

function numberField(args: Record<string, unknown>, key: string, fallback: number): number {
  const value = args[key];
  return typeof value === "number" && Number.isFinite(value) ? Math.floor(value) : fallback;
}

async function absolutePath(ctx: StepCtx, path: string): Promise<string | null> {
  const eff = await ctx.effect("fs.absolutePath", { path }, { class: "pure" });
  if (!eff.ok) return null;
  const value = asRecord(eff.value);
  return typeof value.abs === "string" ? value.abs : path;
}

function splitLines(text: string): string[] {
  if (text === "") return [];
  const lines = text.split("\n");
  if (text.endsWith("\n")) lines.pop();
  return lines;
}

function fail(prefix: string, error: unknown): ToolResult {
  return { output: `${prefix}: ${String(error ?? "error")}`, isError: true };
}

export async function readTool(ctx: StepCtx, args: Record<string, unknown>): Promise<ToolResult> {
  const path = stringField(args, "path");
  if (path === "") return fail("Read failed", "path required");
  if (path === TODO_PATH) {
    return { output: `[${TODO_PATH}]\n${JSON.stringify(readTodo(ctx), null, 2)}` };
  }
  const abs = await absolutePath(ctx, path);
  if (abs === null) return fail("Read failed", "cannot resolve path");
  const fullEff = await ctx.effect("fs.read", { path: abs }, { class: "pure" });
  if (!fullEff.ok) return fail("Read failed", fullEff.error);
  const content = String(asRecord(fullEff.value).content ?? "");
  const tag = ctx.tag32(content);
  const allLines = splitLines(content);
  const offset = Math.max(0, numberField(args, "offset", 0));
  const limit = Math.max(1, numberField(args, "limit", MAX_READ_LINES));
  const maxLines = Math.min(limit, MAX_READ_LINES);
  const shown: string[] = [];
  let chars = 0;
  let truncated = false;
  for (let index = offset; index < allLines.length; index += 1) {
    if (shown.length >= maxLines) {
      truncated = true;
      break;
    }
    const line = allLines[index];
    if (chars + line.length + 1 > MAX_READ_CHARS && shown.length > 0) {
      truncated = true;
      break;
    }
    shown.push(`${index + 1}:${line}`);
    chars += line.length + 1;
  }
  if (!truncated && offset + shown.length < allLines.length) truncated = true;
  const lineNumbers: number[] = [];
  for (let i = 0; i < shown.length; i += 1) lineNumbers.push(offset + i + 1);
  registerRead(ctx, abs, tag, lineNumbers);
  let output = `[${abs}#${tag}]`;
  if (shown.length > 0) output += "\n" + shown.join("\n");
  if (truncated) {
    output += `\n[truncated: use offset=${offset + shown.length} to continue]`;
  }
  return { output };
}

export async function writeTool(ctx: StepCtx, args: Record<string, unknown>): Promise<ToolResult> {
  const path = stringField(args, "path");
  const content = typeof args.content === "string" ? args.content : "";
  if (path === "") return fail("Write failed", "path required");
  if (typeof args.content !== "string") return fail("Write failed", "content string required");
  if (path === TODO_PATH) {
    const result = writeTodo(ctx, content);
    if (!result.ok) return fail("Write failed", result.error);
    return { output: `todo updated (${result.count} items)` };
  }
  const abs = await absolutePath(ctx, path);
  if (abs === null) return fail("Write failed", "cannot resolve path");
  const eff = await ctx.effect("fs.write", { path: abs, content }, { class: "idempotent" });
  if (!eff.ok) return fail("Write failed", eff.error);
  const bytes = numberField(asRecord(eff.value), "bytes", content.length);
  const tag = ctx.tag32(content);
  const lines = splitLines(content).map((_, index) => index + 1);
  registerAuthored(ctx, abs, tag, lines);
  return { output: `[${abs}#${tag}]\nwrote ${bytes} bytes` };
}

export async function editTool(ctx: StepCtx, args: Record<string, unknown>): Promise<ToolResult> {
  const patch = stringField(args, "input");
  if (patch === "") return fail("Edit failed", "input patch required");
  const eff = await ctx.effect("fs.edit", { patch }, { class: "atMostOnce" });
  if (!eff.ok) return fail("Edit failed", eff.error);
  const value = asRecord(eff.value);
  const files = Array.isArray(value.files) ? value.files : [];
  for (const raw of files) {
    const file = asRecord(raw);
    if (typeof file.path !== "string" || typeof file.tag !== "string") continue;
    const text = typeof file.text === "string" ? file.text : "";
    const seen: number[] = [];
    const matcher = /^\s*(\d+):/gm;
    let match: RegExpExecArray | null = matcher.exec(text);
    while (match !== null) {
      seen.push(Number.parseInt(match[1], 10));
      match = matcher.exec(text);
    }
    registerEdit(ctx, file.path, file.tag, seen);
  }
  const output = typeof value.text === "string" && value.text !== ""
    ? value.text
    : files.map((item) => String(asRecord(item).text ?? "")).filter((t) => t !== "").join("\n");
  return { output: output === "" ? "edit applied" : output };
}

export async function lsTool(ctx: StepCtx, args: Record<string, unknown>): Promise<ToolResult> {
  const path = stringField(args, "path") || ".";
  const abs = await absolutePath(ctx, path);
  if (abs === null) return fail("Ls failed", "cannot resolve path");
  const eff = await ctx.effect("fs.listDir", { path: abs }, { class: "pure" });
  if (!eff.ok) return fail("Ls failed", eff.error);
  const entries = Array.isArray(asRecord(eff.value).entries) ? (asRecord(eff.value).entries as unknown[]) : [];
  const long = args.long === true;
  const lines = entries.map((raw) => {
    const entry = asRecord(raw);
    const name = typeof entry.name === "string" ? entry.name : "";
    const isDir = entry.isDir === true;
    if (!long) return isDir ? `${name}/` : name;
    const size = typeof entry.size === "number" ? entry.size : 0;
    const mtime = typeof entry.mtimeMs === "number" ? entry.mtimeMs : 0;
    return `${isDir ? "d" : "-"} ${String(size).padStart(8)} ${String(mtime)} ${isDir ? name + "/" : name}`;
  });
  return { output: lines.join("\n") };
}

interface WalkEntry {
  abs: string;
  rel: string;
  isDir: boolean;
  size: number;
}

async function walkFiles(
  ctx: StepCtx,
  rootAbs: string,
  wantDirectories: boolean,
): Promise<WalkEntry[]> {
  const result: WalkEntry[] = [];
  const queue: { abs: string; rel: string }[] = [{ abs: rootAbs, rel: "" }];
  while (queue.length > 0 && result.length < WALK_LIMIT) {
    const current = queue.shift() as { abs: string; rel: string };
    const eff = await ctx.effect("fs.listDir", { path: current.abs }, { class: "pure" });
    if (!eff.ok) continue;
    const entries = Array.isArray(asRecord(eff.value).entries)
      ? (asRecord(eff.value).entries as unknown[])
      : [];
    for (const raw of entries) {
      const entry = asRecord(raw);
      const name = typeof entry.name === "string" ? entry.name : "";
      if (name === "") continue;
      const rel = current.rel === "" ? name : `${current.rel}/${name}`;
      const abs = `${current.abs}/${name}`;
      const isDir = entry.isDir === true;
      const size = typeof entry.size === "number" ? entry.size : 0;
      if (isDir) {
        if (wantDirectories) result.push({ abs, rel, isDir, size });
        queue.push({ abs, rel });
      } else {
        result.push({ abs, rel, isDir, size });
      }
      if (result.length >= WALK_LIMIT) break;
    }
  }
  return result;
}

function globToRegExp(pattern: string): RegExp {
  let regex = "^";
  let i = 0;
  while (i < pattern.length) {
    const ch = pattern[i];
    if (ch === "*") {
      if (pattern[i + 1] === "*") {
        i += 2;
        if (pattern[i] === "/") {
          regex += "(?:.*/)?";
          i += 1;
        } else {
          regex += ".*";
        }
      } else {
        regex += "[^/]*";
        i += 1;
      }
    } else if (ch === "?") {
      regex += "[^/]";
      i += 1;
    } else {
      regex += ch.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
      i += 1;
    }
  }
  return new RegExp(regex + "$");
}

export async function globTool(ctx: StepCtx, args: Record<string, unknown>): Promise<ToolResult> {
  const pattern = stringField(args, "pattern");
  if (pattern === "") return fail("Glob failed", "pattern required");
  const basePath = stringField(args, "path") || ".";
  const rootAbs = await absolutePath(ctx, basePath);
  if (rootAbs === null) return fail("Glob failed", "cannot resolve path");
  const matcher = globToRegExp(pattern);
  const entries = await walkFiles(ctx, rootAbs, false);
  const matches = entries.filter((entry) => matcher.test(entry.rel)).map((entry) => entry.rel);
  const limited = matches.slice(0, GLOB_LIMIT);
  return { output: limited.join("\n"), details: { count: limited.length, truncated: matches.length > GLOB_LIMIT } };
}

export async function grepTool(ctx: StepCtx, args: Record<string, unknown>): Promise<ToolResult> {
  const pattern = stringField(args, "pattern");
  if (pattern === "") return fail("Grep failed", "pattern required");
  const flags = args.ignoreCase === true ? "i" : "";
  let regex: RegExp;
  try {
    regex = new RegExp(pattern, flags);
  } catch (err) {
    return fail("Grep failed", err instanceof Error ? err.message : String(err));
  }
  const basePath = stringField(args, "path") || ".";
  const rootAbs = await absolutePath(ctx, basePath);
  if (rootAbs === null) return fail("Grep failed", "cannot resolve path");
  const globPattern = stringField(args, "glob");
  const globMatcher = globPattern === "" ? null : globToRegExp(globPattern);
  const limit = Math.max(1, numberField(args, "limit", GREP_DEFAULT_LIMIT));
  const entries = await walkFiles(ctx, rootAbs, false);
  const matches: string[] = [];
  const seenByPath = new Map<string, { tag: string; lines: number[] }>();
  for (const entry of entries) {
    if (matches.length >= limit) break;
    if (entry.isDir) continue;
    if (globMatcher !== null && !globMatcher.test(entry.rel)) continue;
    if (entry.size > GREP_SKIP_BYTES) continue;
    const eff = await ctx.effect("fs.read", { path: entry.abs }, { class: "pure" });
    if (!eff.ok) continue;
    const content = String(asRecord(eff.value).content ?? "");
    if (content.includes("\u0000")) continue;
    const lines = splitLines(content);
    for (let index = 0; index < lines.length && matches.length < limit; index += 1) {
      if (!regex.test(lines[index])) continue;
      matches.push(`${entry.rel}:${index + 1}:${lines[index].slice(0, MAX_GREP_LINE)}`);
      const existing = seenByPath.get(entry.abs);
      if (existing === undefined) seenByPath.set(entry.abs, { tag: "", lines: [index + 1] });
      else existing.lines.push(index + 1);
    }
  }
  for (const [abs, info] of seenByPath) {
    const eff = await ctx.effect("fs.read", { path: abs }, { class: "pure" });
    if (!eff.ok) continue;
    const content = String(asRecord(eff.value).content ?? "");
    registerRead(ctx, abs, ctx.tag32(content), info.lines);
  }
  return { output: matches.join("\n") };
}

export async function dispatchCodingTool(
  name: string,
  args: Record<string, unknown>,
  ctx: StepCtx,
): Promise<ToolResult> {
  if (name === "Read") return await readTool(ctx, args);
  if (name === "Write") return await writeTool(ctx, args);
  if (name === "Edit") return await editTool(ctx, args);
  if (name === "Ls") return await lsTool(ctx, args);
  if (name === "Grep") return await grepTool(ctx, args);
  if (name === "Glob") return await globTool(ctx, args);
  if (name === "Bash") return await runBash(ctx, args);
  if (name === "read-image") return await readImage(ctx, args);
  return { output: `unknown coding tool: ${name}`, isError: true };
}

export function patchPaths(raw: string): string[] {
  const paths = new Set<string>();
  const matcher = /^\s*\[([^#\]]+)#[A-Za-z0-9]+\]/gm;
  let match: RegExpExecArray | null = matcher.exec(raw);
  while (match !== null) {
    paths.add(match[1]);
    match = matcher.exec(raw);
  }
  return Array.from(paths).sort();
}

export function textfileEntries(ctx: StepCtx): number {
  return Object.keys(loadTextfile(ctx)).length;
}

export { docValue };
