// opencode 用量（usage）与路由鉴权（route_auth）移植测试。
import { expect, test } from "bun:test";
import { sha256 } from "../support/engine/crypto.ts";
import { clearNetRequests, netRequests, setNetHandler } from "../support/engine/net.ts";
import { resetAuthStoreCache } from "../../extensions/providers/opencode/auth_store.ts";
import { fetchGoUsage, isGoModelKey } from "../../extensions/providers/opencode/usage.ts";
import {
  opencodeSessionId,
  resolveRouteApiKey,
  routeWireOptions,
} from "../../extensions/providers/opencode/route_auth.ts";
import { configure } from "./helpers.ts";

test("usage: fetchGoUsage 端点/头/窗口归一与错误分类", async () => {
  configure({});
  let seenUrl = "";
  let seenHeaders: string[] = [];
  setNetHandler((req) => {
    seenUrl = req.url;
    seenHeaders = req.headers ?? [];
    return {
      status: 200,
      body: JSON.stringify({
        usage: {
          rolling: { status: "ok", percent: 12, resetsAt: "2026-01-01T00:00:00Z", extra: 1 },
          weekly: { percent: 30, bogus: true },
          monthly: {},
        },
      }),
    };
  });

  const ok = await fetchGoUsage({
    apiKey: "key-1",
    server: "https://opencode.ai/console",
    orgId: "org-1",
  });
  expect(seenUrl).toBe("https://opencode.ai/zen/go/v1/usage");
  expect(seenHeaders).toEqual(["accept: application/json", "authorization: Bearer key-1", "x-opencode-org-id: org-1"]);
  expect(ok).toEqual({
    ok: true,
    usage: {
      rolling: { status: "ok", percent: 12, resetsAt: "2026-01-01T00:00:00Z" },
      weekly: { percent: 30 },
    },
  });

  // console.opencode.ai 形状的 server 被改写到 opencode.ai 源。
  setNetHandler((req) => {
    seenUrl = req.url;
    return { status: 401, body: "" };
  });
  const unauth = await fetchGoUsage({ apiKey: "k", server: "https://console.opencode.ai/console" });
  expect(seenUrl).toBe("https://opencode.ai/zen/go/v1/usage");
  expect(unauth).toEqual({ ok: false, error: "unauthorized", status: 401 });

  setNetHandler(() => ({ status: 403, body: "" }));
  expect(await fetchGoUsage({ apiKey: "k" })).toEqual({
    ok: false,
    error: "no_subscription",
    status: 403,
  });

  setNetHandler(() => {
    throw new Error("boom");
  });
  expect(await fetchGoUsage({ apiKey: "k" })).toEqual({ ok: false, error: "network_error" });

  clearNetRequests();
  expect(await fetchGoUsage({ apiKey: "   " })).toEqual({ ok: false, error: "no_credential" });
  expect(netRequests().length).toBe(0);

  expect(isGoModelKey("opencode-go/glm-5.2")).toBe(true);
  expect(isGoModelKey("opencode/zen-free")).toBe(false);
  expect(isGoModelKey(42)).toBe(false);
});

test("route_auth: 会话稳定 id、credential 优先解析、wire 头与服务会话头", () => {
  const sessionPath = "/tmp/sessions/abc.jsonl";
  expect(opencodeSessionId(sessionPath)).toBe(sha256(sessionPath).slice(0, 32));

  configure({
    opencodeAuthContent: JSON.stringify({
      "opencode-go": {
        type: "oauth",
        access: "cred-token",
        refresh: "r",
        expires: 0,
        orgId: "org-9",
      },
    }),
  });
  resetAuthStoreCache();

  // credential 引用优先现取。
  expect(
    resolveRouteApiKey({ model: "glm-5.2", credential: "opencode-go", apiKey: "route-key" }, "fallback"),
  ).toBe("cred-token");
  // 显式 credential 缺失 → 回落 route.apiKey，绝不回落全局 fallback（防串 provider）。
  expect(
    resolveRouteApiKey({ model: "glm-5.2", credential: "missing-provider", apiKey: "route-key" }, "fallback"),
  ).toBe("route-key");
  expect(resolveRouteApiKey({ model: "glm-5.2", credential: "missing-provider" }, "fallback")).toBe("");
  // 无 credential 引用：route.apiKey → fallbackKey。
  expect(resolveRouteApiKey({ model: "m", apiKey: "route-key" }, "fallback")).toBe("route-key");
  expect(resolveRouteApiKey({ model: "m" }, "fallback")).toBe("fallback");

  const opts = routeWireOptions(
    {
      model: "glm-5.2",
      auth: "bearer",
      headers: ["user-agent: thinkingjs/1.0"],
      sessionHeader: true,
    },
    sessionPath,
  );
  expect(opts).toEqual({
    auth: "bearer",
    headers: ["user-agent: thinkingjs/1.0", "x-opencode-session: " + opencodeSessionId(sessionPath)],
  });

  const viaCredential = routeWireOptions(
    { model: "glm-5.2", credential: "opencode-go", sessionHeader: true },
    sessionPath,
  );
  expect(viaCredential.headers).toContain("x-opencode-org-id: org-9");

  // 缺凭证 / 无 credential 引用的路由绝不发 org 头。
  const missingCredential = routeWireOptions(
    { model: "glm-5.2", credential: "missing-provider", apiKey: "route-key" },
    sessionPath,
  );
  expect(missingCredential.headers ?? []).not.toContain("x-opencode-org-id: org-9");

  const noSession = routeWireOptions({ model: "m", sessionHeader: true }, "");
  expect(noSession).toEqual({});
});
