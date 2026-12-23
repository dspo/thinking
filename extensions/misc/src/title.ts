// 标题派生：首条 user 文本去换行截 60 字符；仅在首次 assistant 文本出现且标题为空占位时写回。

interface SnapshotEntry {
  kind?: string;
  body?: Record<string, unknown>;
}

function messageText(body: Record<string, unknown> | undefined): string {
  if (!body) return "";
  const message = body.message;
  if (!message || typeof message !== "object") return "";
  const content = (message as Record<string, unknown>).content;
  if (typeof content === "string") return content;
  if (!Array.isArray(content)) return "";
  const parts: string[] = [];
  for (const raw of content) {
    if (raw && typeof raw === "object") {
      const block = raw as Record<string, unknown>;
      if (block.type === "text" && typeof block.text === "string") parts.push(block.text);
    }
  }
  return parts.join("");
}

export function titleFromText(text: string): string {
  return text.replace(/\r?\n/g, " ").replace(/\s+/g, " ").trim().slice(0, 60);
}

export function deriveSessionTitle(entries: unknown[]): string {
  for (const raw of entries) {
    const entry = (raw && typeof raw === "object" ? raw : {}) as SnapshotEntry;
    if (entry.kind !== "user") continue;
    const text = titleFromText(messageText(entry.body));
    if (text !== "") return text;
  }
  return "";
}

export function titleIsUnset(meta: Record<string, unknown>): boolean {
  const raw = meta.title;
  if (typeof raw !== "string") return true;
  const trimmed = raw.trim();
  return trimmed === "" || trimmed === "New session";
}

export function titleUpdateFor(
  meta: Record<string, unknown>,
  entries: unknown[],
  assistantHasText: boolean,
): Record<string, unknown> | null {
  if (!assistantHasText || !titleIsUnset(meta)) return null;
  const title = deriveSessionTitle(entries);
  if (title === "") return null;
  return { ...meta, title };
}
