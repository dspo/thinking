export const TODO_PATH = "--THINKING-TODO--";

export interface TodoItem {
  id: string;
  text: string;
  status: "todo" | "doing" | "done";
}

export interface TodoDoc {
  items: TodoItem[];
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

export function readTodo(ctx: StepCtx): TodoDoc {
  const session = (ctx.session ?? {}) as { docs?: Record<string, { value?: unknown } | unknown> };
  const envelope = session.docs?.["todo"];
  const value =
    envelope && typeof envelope === "object" && "value" in envelope
      ? (envelope as { value?: unknown }).value
      : envelope;
  if (!isRecord(value) || !Array.isArray(value.items)) return { items: [] };
  const items: TodoItem[] = [];
  for (const raw of value.items) {
    if (!isRecord(raw)) continue;
    if (typeof raw.id !== "string" || typeof raw.text !== "string") continue;
    if (raw.status !== "todo" && raw.status !== "doing" && raw.status !== "done") continue;
    items.push({ id: raw.id, text: raw.text, status: raw.status });
  }
  return { items };
}

export function parseTodo(content: string): { ok: true; doc: TodoDoc } | { ok: false; error: string } {
  let parsed: unknown;
  try {
    parsed = JSON.parse(content);
  } catch {
    return { ok: false, error: "todo document must be valid JSON" };
  }
  if (!isRecord(parsed) || !Array.isArray(parsed.items)) {
    return { ok: false, error: "todo document must be an object with items array" };
  }
  const items: TodoItem[] = [];
  const ids = new Set<string>();
  for (const raw of parsed.items) {
    if (!isRecord(raw)) return { ok: false, error: "todo item must be object" };
    if (typeof raw.id !== "string" || raw.id.trim() === "") {
      return { ok: false, error: "todo item id must be non-empty string" };
    }
    if (typeof raw.text !== "string") return { ok: false, error: "todo item text must be string" };
    if (raw.status !== "todo" && raw.status !== "doing" && raw.status !== "done") {
      return { ok: false, error: "todo item status must be todo|doing|done" };
    }
    if (ids.has(raw.id)) return { ok: false, error: "todo item id must be unique" };
    ids.add(raw.id);
    items.push({ id: raw.id, text: raw.text, status: raw.status });
  }
  return { ok: true, doc: { items } };
}

export function writeTodo(ctx: StepCtx, content: string): { ok: true; count: number } | { ok: false; error: string } {
  const parsed = parseTodo(content);
  if (!parsed.ok) return parsed;
  ctx.setDoc("todo", 1, parsed.doc);
  return { ok: true, count: parsed.doc.items.length };
}
