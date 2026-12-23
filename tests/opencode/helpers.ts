// opencode 移植测试的公共夹具：临时目录、opencode v2 凭证库 schema、全局配置/垫片重置。
import { Database } from "bun:sqlite";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { clearNetRequests, setNetHandler } from "../support/engine/net.ts";
import { drainEvents } from "../support/engine/runtime.ts";

export const CREDENTIAL_SCHEMA = `CREATE TABLE IF NOT EXISTS credential (
  id text PRIMARY KEY,
  integration_id text,
  label text NOT NULL,
  value text NOT NULL,
  connector_id text,
  method_id text,
  active integer,
  time_created integer NOT NULL,
  time_updated integer NOT NULL)`;

export function tempDir(prefix = "thinking-opencode-"): string {
  return mkdtempSync(join(tmpdir(), prefix));
}

export function createCredentialDb(dbPath: string): Database {
  const db = new Database(dbPath);
  db.exec(CREDENTIAL_SCHEMA);
  return db;
}

export interface InsertRowOptions {
  id?: string;
  label?: string;
  active?: number;
  time?: number;
}

export function insertCredentialRow(
  db: Database,
  integration: string,
  value: unknown,
  opts: InsertRowOptions = {},
): string {
  const now = opts.time ?? Date.now();
  const id = opts.id ?? `cred_seed_${integration}_${now}_${Math.random().toString(16).slice(2)}`;
  db.query(
    "INSERT INTO credential (id, integration_id, label, value, active, time_created, time_updated) VALUES (?, ?, ?, ?, ?, ?, ?)",
  ).run(
    id,
    integration,
    opts.label ?? "fixture",
    JSON.stringify(value),
    opts.active ?? 1,
    now,
    now,
  );
  return id;
}

export function latestDbRow(
  db: Database,
  integration: string,
): { id: string; value: unknown; active: number } | null {
  const row = db
    .query(
      "SELECT id, value, active FROM credential WHERE integration_id = ? ORDER BY active DESC, time_created DESC, id DESC LIMIT 1",
    )
    .get(integration) as { id: string; value: string; active: number } | null;
  if (row === null) return null;
  return { id: row.id, value: JSON.parse(row.value) as unknown, active: row.active };
}

export function countRows(db: Database, integration: string): number {
  const row = db
    .query("SELECT COUNT(*) AS n FROM credential WHERE integration_id = ?")
    .get(integration) as { n: number };
  return row.n;
}

/** 重置全局配置、授予库映射、垫片事件与网络请求。 */
export function configure(
  config: Record<string, string | undefined>,
  grantedStores: Record<string, string> = {},
): void {
  (globalThis as { __config?: unknown }).__config = config;
  (globalThis as { __grantedStores?: unknown }).__grantedStores = grantedStores;
  drainEvents();
  clearNetRequests();
  setNetHandler(null);
}
