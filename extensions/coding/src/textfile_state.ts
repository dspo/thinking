// textfile 文档状态维护：所有出处（tag/provenance/seen/issued）只在 session docs 中。
export interface TextfileEntry {
  tag: string;
  provenance: "authored" | "restricted";
  seen: number[];
  issued: string[];
  snapshotRefs?: string[];
}

export type TextfileState = Record<string, TextfileEntry>;

interface DocEnvelope {
  value?: unknown;
}

export function docValue(ctx: StepCtx, name: string): Record<string, unknown> {
  const session = (ctx.session ?? {}) as { docs?: Record<string, DocEnvelope | unknown> };
  const envelope = session.docs?.[name];
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as DocEnvelope).value
      : envelope;
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

export function loadTextfile(ctx: StepCtx): TextfileState {
  const raw = docValue(ctx, "textfile");
  const state: TextfileState = {};
  for (const [path, value] of Object.entries(raw)) {
    if (!value || typeof value !== "object") continue;
    const entry = value as Record<string, unknown>;
    state[path] = {
      tag: typeof entry.tag === "string" ? entry.tag : "",
      provenance: entry.provenance === "authored" ? "authored" : "restricted",
      seen: Array.isArray(entry.seen)
        ? entry.seen.filter((n): n is number => typeof n === "number").sort((a, b) => a - b)
        : [],
      issued: Array.isArray(entry.issued)
        ? entry.issued.filter((n): n is string => typeof n === "string")
        : [],
    };
  }
  return state;
}

export function saveTextfile(ctx: StepCtx, state: TextfileState): void {
  ctx.setDoc("textfile", 1, state);
}

function mergeSeen(existing: number[], added: number[]): number[] {
  const merged = new Set<number>(existing);
  for (const line of added) if (Number.isInteger(line) && line > 0) merged.add(line);
  return Array.from(merged).sort((a, b) => a - b);
}

export function registerRead(ctx: StepCtx, path: string, tag: string, lines: number[]): void {
  const state = loadTextfile(ctx);
  const previous = state[path];
  const provenance = previous?.provenance === "authored" ? "authored" : "restricted";
  state[path] = {
    tag,
    provenance,
    seen: mergeSeen(previous?.seen ?? [], lines),
    issued: previous?.issued !== undefined && previous.issued.includes(tag)
      ? previous.issued
      : [...(previous?.issued ?? []), tag],
  };
  saveTextfile(ctx, state);
}

export function registerAuthored(ctx: StepCtx, path: string, tag: string, lines: number[]): void {
  const state = loadTextfile(ctx);
  const previous = state[path];
  state[path] = {
    tag,
    provenance: "authored",
    seen: lines,
    issued: previous?.issued !== undefined && previous.issued.includes(tag)
      ? previous.issued
      : [...(previous?.issued ?? []), tag],
  };
  saveTextfile(ctx, state);
}

export function registerEdit(
  ctx: StepCtx,
  path: string,
  tag: string,
  seenLines: number[],
): void {
  const state = loadTextfile(ctx);
  const previous = state[path];
  state[path] = {
    tag,
    provenance: previous?.provenance ?? "restricted",
    seen: mergeSeen(previous?.seen ?? [], seenLines),
    issued: previous?.issued !== undefined && previous.issued.includes(tag)
      ? previous.issued
      : [...(previous?.issued ?? []), tag],
  };
  saveTextfile(ctx, state);
}
