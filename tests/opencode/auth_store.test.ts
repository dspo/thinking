// opencode 凭证存储（auth_store）：SQLite 凭证库 RMW、未知字段保留、摘要、fallback、authContent、ensureFresh。
import { expect, test } from "bun:test";
import { join } from "node:path";
import {
  ensureFresh,
  getAuthSummary,
  getCredential,
  readCredentialEntry,
  resetAuthStoreCache,
  saveApiCredential,
  saveOAuthCredential,
  updateCredential,
} from "../../extensions/providers/opencode/auth_store.ts";
import { clearNetRequests, netRequests, setNetHandler } from "../support/engine/net.ts";
import {
  configure,
  countRows,
  createCredentialDb,
  insertCredentialRow,
  latestDbRow,
  tempDir,
} from "./helpers.ts";

test("auth_store: 读库、摘要、RMW 保留未知字段、不碰其它集成行", () => {
  const dir = tempDir();
  const dbPath = join(dir, "opencode.db");
  const db = createCredentialDb(dbPath);
  insertCredentialRow(db, "other", { type: "key", key: "other-key" });
  insertCredentialRow(db, "opencode-go", {
    type: "oauth",
    methodID: "custom-method",
    refresh: "seed-refresh",
    access: "seed-access",
    expires: Date.now() + 3600_000,
    metadata: {
      server: "https://opencode.ai/console",
      accountID: "acc-seed",
      email: "seed@example.com",
      orgID: "org-seed",
      orgName: "Seed Org",
      extraField: "keep-me",
    },
  });

  resetAuthStoreCache();
  configure({ opencodeAuthStore: "opencode" }, { opencode: dbPath });

  expect(getCredential("opencode-go")).toBe("seed-access");
  expect(getCredential("opencode")).toBeNull();
  expect(getAuthSummary("opencode-go")).toEqual({
    authed: true,
    type: "oauth",
    email: "seed@example.com",
    orgName: "Seed Org",
  });
  const entry = readCredentialEntry("opencode-go");
  expect(entry).not.toBeNull();
  expect(entry?.methodID).toBe("custom-method");
  expect(entry?.opencodeMetadata).toEqual({
    server: "https://opencode.ai/console",
    accountID: "acc-seed",
    email: "seed@example.com",
    orgID: "org-seed",
    orgName: "Seed Org",
    extraField: "keep-me",
  });

  // RMW：更新 access/expires，保留 methodID 与 metadata 未知字段；更新现有行（不新增行）。
  updateCredential("opencode-go", { access: "new-access", expires: 424242 });

  const row = latestDbRow(db, "opencode-go");
  expect(row).not.toBeNull();
  expect(row?.value).toMatchObject({
    type: "oauth",
    methodID: "custom-method",
    access: "new-access",
    refresh: "seed-refresh",
    expires: 424242,
    metadata: {
      accountID: "acc-seed",
      email: "seed@example.com",
      orgID: "org-seed",
      orgName: "Seed Org",
      extraField: "keep-me",
    },
  });
  expect(countRows(db, "opencode-go")).toBe(1);
  expect(countRows(db, "other")).toBe(1);
  expect(latestDbRow(db, "other")?.value).toEqual({ type: "key", key: "other-key" });

  // API key 凭证：库内形 {"type":"key","key":...}。
  saveApiCredential("opencode", "zen-key");
  expect(latestDbRow(db, "opencode")?.value).toEqual({ type: "key", key: "zen-key" });
  expect(getCredential("opencode")).toBe("zen-key");
  expect(getAuthSummary("opencode")).toEqual({ authed: true, type: "api" });

  // saveOAuthCredential 保留未知字段。
  saveOAuthCredential("opencode-go", {
    access: "oauth-access-2",
    refresh: "oauth-refresh-2",
    expires: 0,
    email: "new@example.com",
    orgName: "New Org",
    server: "https://opencode.ai/console",
  });
  const row2 = latestDbRow(db, "opencode-go");
  expect(row2?.value).toMatchObject({
    type: "oauth",
    methodID: "custom-method",
    access: "oauth-access-2",
    refresh: "oauth-refresh-2",
    expires: 0,
    metadata: { email: "new@example.com", orgName: "New Org", extraField: "keep-me" },
  });
  expect(getCredential("not-a-provider")).toBeNull();
  db.close();
});

test("auth_store: env API key 兜底与 authContent 只读视图", () => {
  resetAuthStoreCache();
  configure({ opencodeAuthStore: "", opencodeApiKey: " env-key " });
  expect(getCredential("opencode-go")).toBe("env-key");
  expect(getCredential("opencode")).toBe("env-key");
  expect(getCredential("other")).toBeNull();

  // authContent 优先于库与 env fallback；expires=0 不自动刷新。
  configure({
    opencodeAuthContent: JSON.stringify({
      opencode: { type: "oauth", access: "content-access", refresh: "content-refresh", expires: 0 },
    }),
    opencodeApiKey: "env-key",
  });
  expect(getCredential("opencode")).toBe("content-access");
  expect(getAuthSummary("opencode")).toEqual({ authed: true, type: "oauth" });
  expect(getCredential("opencode-go")).toBe("env-key");
});

test("auth_store: ensureFresh 近过期刷新写回、并发去重、force 强刷", async () => {
  const dir = tempDir();
  const dbPath = join(dir, "opencode.db");
  const db = createCredentialDb(dbPath);
  insertCredentialRow(db, "opencode-go", {
    type: "oauth",
    methodID: "device",
    refresh: "seed-refresh",
    access: "stale-access",
    expires: Date.now() - 1000,
    metadata: {
      server: "https://console.opencode.ai",
      email: "a@example.com",
      extraField: "keep-me",
    },
  });
  resetAuthStoreCache();
  configure({ opencodeAuthStore: "opencode" }, { opencode: dbPath });

  let calls = 0;
  setNetHandler(async (req) => {
    calls++;
    expect(req.url).toBe("https://console.opencode.ai/auth/device/token");
    const body = JSON.parse(req.body ?? "{}") as { grant_type?: string };
    expect(body.grant_type).toBe("refresh_token");
    return {
      status: 200,
      body: JSON.stringify({
        access_token: `fresh-access-${calls}`,
        refresh_token: `fresh-refresh-${calls}`,
        expires_in: 3600,
      }),
    };
  });

  // 并发调用共享同一个在途刷新。
  const [a, b] = await Promise.all([ensureFresh("opencode-go"), ensureFresh("opencode-go")]);
  expect(a).toBe("fresh-access-1");
  expect(b).toBe("fresh-access-1");
  expect(calls).toBe(1);

  const row = latestDbRow(db, "opencode-go");
  expect(row?.value).toMatchObject({
    type: "oauth",
    methodID: "device",
    access: "fresh-access-1",
    refresh: "fresh-refresh-1",
    metadata: { email: "a@example.com", extraField: "keep-me" },
  });

  // 已新鲜：不再刷网。
  clearNetRequests();
  expect(await ensureFresh("opencode-go")).toBe("fresh-access-1");
  expect(netRequests().length).toBe(0);

  // force 强刷（401 后重试用）。
  expect(await ensureFresh("opencode-go", { force: true })).toBe("fresh-access-2");
  expect(netRequests().length).toBe(1);
  expect(calls).toBe(2);
  db.close();
});
