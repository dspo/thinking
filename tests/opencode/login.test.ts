// opencode 登录编排（login + console + catalog + usage）：mock console 全流程 + 取消。
import { expect, test } from "bun:test";
import { existsSync } from "node:fs";
import { join } from "node:path";
import { cancelLogin, isLoginInProgress, startDeviceLogin } from "../../extensions/providers/opencode/login.ts";
import { settleAll } from "../../extensions/providers/inflight.ts";
import { DEVICE_GRANT_TYPE } from "../../extensions/providers/opencode/console.ts";
import { sleep, waitForEvent, type EngineEvent } from "../support/engine/runtime.ts";
import { setNetHandler } from "../support/engine/net.ts";
import {
  configure,
  createCredentialDb,
  latestDbRow,
  tempDir,
} from "./helpers.ts";

const GO_MODEL = {
  id: "glm-5.2",
  name: "GLM 5.2",
  api: { messages: { base_url: "http://mock.local/anthropic/v1" } },
  limit: { context: 200000, output: 8192 },
  capabilities: { tools: { supported: true }, reasoning: { supported: true } },
};

const ZEN_FREE_MODEL = {
  id: "zen-free",
  name: "Zen Free",
  api: { "chat-completions": { base_url: "http://mock.local/zen/v1" } },
  limit: { context: 128000, output: 4096 },
  capabilities: { tools: { supported: true }, reasoning: { supported: false } },
  cost: { text: { input: { price: 0 } } },
};

function loginEvents(events: EngineEvent[]): Array<Record<string, unknown>> {
  return events
    .filter((e) => e.type === "login")
    .map((e) => e.payload as Record<string, unknown>);
}

test("login: device flow 全流程 → code/success 事件 + 凭证落库 + 目录/用量刷新", async () => {
  const dir = tempDir();
  const dbPath = join(dir, "opencode.db");
  const db = createCredentialDb(dbPath);
  const cachePath = join(dir, "models-cache.json");
  configure(
    {
      opencodeAuthStore: "opencode",
      opencodeConsoleBase: "http://mock.local",
      opencodeGoBase: "http://mock.local/inference/go",
      opencodeZenBase: "http://mock.local/zen",
      opencodeModelsCachePath: cachePath,
    },
    { opencode: dbPath },
  );

  let pendingPolls = 1;
  setNetHandler((req) => {
    const url = req.url;
    if (url === "http://mock.local/auth/device/code") {
      return {
        status: 200,
        body: JSON.stringify({
          device_code: "dev-1",
          user_code: "ABCD-1234",
          verification_uri: "https://opencode.ai/device",
          verification_uri_complete: "https://opencode.ai/device?code=ABCD-1234",
          expires_in: 600,
          interval: 0.02,
        }),
      };
    }
    if (url === "http://mock.local/auth/device/token") {
      const body = JSON.parse(req.body ?? "{}") as { grant_type?: string };
      if (body.grant_type === DEVICE_GRANT_TYPE) {
        if (pendingPolls > 0) {
          pendingPolls--;
          return { status: 400, body: JSON.stringify({ error: "authorization_pending" }) };
        }
        return {
          status: 200,
          body: JSON.stringify({
            access_token: "tok-access",
            refresh_token: "tok-refresh",
            expires_in: 3600,
          }),
        };
      }
      return { status: 400, body: JSON.stringify({ error: "bad_grant" }) };
    }
    if (url === "http://mock.local/api/user") {
      return { status: 200, body: JSON.stringify({ id: "u-1", email: "dev@example.com" }) };
    }
    if (url === "http://mock.local/api/orgs") {
      return {
        status: 200,
        body: JSON.stringify([
          { id: "z-2", name: "Beta" },
          { id: "a-1", name: "Alpha" },
        ]),
      };
    }
    if (url === "http://mock.local/inference/go/v1/models") {
      return { status: 200, body: JSON.stringify({ data: [GO_MODEL] }) };
    }
    if (url === "http://mock.local/zen/v1/models") {
      return { status: 200, body: JSON.stringify({ data: [ZEN_FREE_MODEL] }) };
    }
    if (url === "http://mock.local/zen/go/v1/usage") {
      return {
        status: 200,
        body: JSON.stringify({
          usage: {
            rolling: { status: "ok", percent: 12, resetsAt: "2026-01-01T00:00:00Z" },
            weekly: { percent: 30 },
          },
        }),
      };
    }
    return { status: 404, body: "" };
  });

  const codePromise = waitForEvent(
    (e) => e.type === "login" && (e.payload as { state?: string }).state === "code",
  );
  const successPromise = waitForEvent(
    (e) => e.type === "login" && (e.payload as { state?: string }).state === "success",
  );
  startDeviceLogin("opencode-go");
  expect(isLoginInProgress()).toBe(true);

  const code = (await codePromise).payload as Record<string, unknown>;
  expect(code).toMatchObject({
    state: "code",
    provider: "opencode-go",
    userCode: "ABCD-1234",
    verificationUri: "https://opencode.ai/device?code=ABCD-1234",
  });
  expect(Number(code.expiresAt)).toBeGreaterThan(Date.now());

  const success = (await successPromise).payload as Record<string, unknown>;
  expect(success).toMatchObject({
    state: "success",
    provider: "opencode-go",
    email: "dev@example.com",
    orgName: "Alpha",
  });
  expect(isLoginInProgress()).toBe(false);

  // 登录成功后的目录刷新 + 用量拉取是 best-effort 收尾。
  await settleAll();
  const allEvents = (globalThis as { __engineEvents?: EngineEvent[] }).__engineEvents ?? [];
  const modelsEvent = allEvents
    .filter((e) => e.type === "models")
    .map((e) => e.payload as Record<string, unknown>)
    .at(-1);
  expect(modelsEvent).toMatchObject({ source: "thinking", ok: true });
  const items = modelsEvent?.items as Array<Record<string, unknown>>;
  expect(items.some((i) => i.provider === "opencode-go" && i.id === "glm-5.2" && i.hasKey === true)).toBe(true);
  const usageEvent = allEvents
    .filter((e) => e.type === "opencode_usage")
    .map((e) => e.payload as Record<string, unknown>)
    .at(-1);
  expect(usageEvent).toMatchObject({ ok: true, usage: { rolling: { percent: 12 } } });

  // 凭证落库（opencode v2 形状；选字典序首组织 Alpha）。
  const row = latestDbRow(db, "opencode-go");
  expect(row?.value).toMatchObject({
    type: "oauth",
    methodID: "device",
    access: "tok-access",
    refresh: "tok-refresh",
    metadata: {
      server: "http://mock.local",
      accountID: "u-1",
      email: "dev@example.com",
      orgID: "a-1",
      orgName: "Alpha",
    },
  });

  // 密钥材料绝不进事件流。
  expect(JSON.stringify(allEvents)).not.toContain("tok-access");
  expect(JSON.stringify(allEvents)).not.toContain("tok-refresh");

  // 目录缓存已写（版本/路由形状）。
  expect(existsSync(cachePath)).toBe(true);
  const cache = JSON.parse(await Bun.file(cachePath).text()) as {
    version: number;
    routes: Record<string, Record<string, unknown>>;
  };
  expect(cache.version).toBe(1);
  expect(cache.routes["opencode-go/glm-5.2"]).toMatchObject({
    model: "glm-5.2",
    baseUrl: "http://mock.local/anthropic/v1",
    wire: "anthropic-messages",
    auth: "bearer",
    credential: "opencode-go",
    sessionHeader: true,
    contextWindow: 200000,
  });
  expect(cache.routes["opencode/zen-free"]).toMatchObject({ apiKey: "public", wire: "openai-completions" });
  db.close();
});

test("login: 取消在途 device flow → cancelled 事件、不落库", async () => {
  const dir = tempDir();
  const dbPath = join(dir, "opencode.db");
  const db = createCredentialDb(dbPath);
  configure(
    {
      opencodeAuthStore: "opencode",
      opencodeConsoleBase: "http://mock.local",
      opencodeModelsCachePath: join(dir, "cache.json"),
    },
    { opencode: dbPath },
  );
  setNetHandler((req) => {
    if (req.url === "http://mock.local/auth/device/code") {
      return {
        status: 200,
        body: JSON.stringify({
          device_code: "dev-cancel",
          user_code: "WXYZ-0000",
          verification_uri: "https://opencode.ai/device",
          verification_uri_complete: "https://opencode.ai/device?code=WXYZ-0000",
          expires_in: 600,
          interval: 0.02,
        }),
      };
    }
    if (req.url === "http://mock.local/auth/device/token") {
      return { status: 400, body: JSON.stringify({ error: "authorization_pending" }) };
    }
    return { status: 404, body: "" };
  });

  const codePromise = waitForEvent(
    (e) => e.type === "login" && (e.payload as { state?: string }).state === "code",
  );
  startDeviceLogin("opencode-go");
  await codePromise;

  expect(cancelLogin()).toBe(true);
  expect(cancelLogin()).toBe(false);
  await sleep(80);

  const events = (globalThis as { __engineEvents?: EngineEvent[] }).__engineEvents ?? [];
  const logins = loginEvents(events);
  expect(logins.some((p) => p.state === "cancelled" && p.provider === "opencode-go")).toBe(true);
  expect(logins.some((p) => p.state === "success")).toBe(false);
  expect(latestDbRow(db, "opencode-go")).toBeNull();
  expect(isLoginInProgress()).toBe(false);
  db.close();
});
