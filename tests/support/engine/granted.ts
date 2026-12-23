// engine:granted Bun 测试垫片：
//   read/write：授予文件直读直写（测试用路径；写自动建父目录）；
//   readStore/writeStore：opencode v2 SQLite 凭证库（credential 表）行级读写。
import { Database } from "bun:sqlite";
import { mkdirSync, readFileSync, renameSync, writeFileSync } from "node:fs";
import { dirname } from "node:path";

export function read(path: string): string {
  return readFileSync(path, "utf8");
}

export function write(path: string, content: string): void {
  mkdirSync(dirname(path), { recursive: true });
  const tmp = path + ".tmp-" + process.pid;
  writeFileSync(tmp, content, { mode: 0o600 });
  renameSync(tmp, path);
}

function storePath(name: string): string {
  const stores = (globalThis as { __grantedStores?: Record<string, string> }).__grantedStores;
  const path = stores?.[name];
  if (path === undefined) throw new Error("granted store not found: " + name);
  return path;
}

export function readStore(name: string, key: string): string {
  const db = new Database(storePath(name));
  try {
    const row = db
      .query(
        "SELECT value FROM credential WHERE integration_id = ? ORDER BY active DESC, time_created DESC, id DESC LIMIT 1",
      )
      .get(key) as { value: string } | null;
    return row === null ? "" : row.value;
  } catch {
    return "";
  } finally {
    db.close();
  }
}

export function writeStore(name: string, key: string, value: string): void {
  const db = new Database(storePath(name));
  try {
    const now = Date.now();
    const row = db
      .query(
        "SELECT id FROM credential WHERE integration_id = ? ORDER BY active DESC, time_created DESC, id DESC LIMIT 1",
      )
      .get(key) as { id: string } | null;
    if (row !== null) {
      db.query("UPDATE credential SET value = ?, time_updated = ? WHERE id = ?").run(value, now, row.id);
      return;
    }
    db.query("UPDATE credential SET active = 0 WHERE integration_id = ?").run(key);
    db.query(
      "INSERT INTO credential (id, integration_id, label, value, active, time_created, time_updated) VALUES (?, ?, ?, ?, 1, ?, ?)",
    ).run(`cred_${key}_${now}_${Math.random().toString(16).slice(2)}`, key, "thinking", value, now, now);
  } finally {
    db.close();
  }
}
