// opencode 目录（catalog）：协议映射、过滤、quirk、缓存往返、current 标记、凭证状态。
import { expect, test } from "bun:test";
import { join } from "node:path";
import { writeFileSync } from "node:fs";
import {
  CATALOG_CACHE_VERSION,
  buildCatalog,
  catalogCachePath,
  credentialStateFromAuth,
  loadCatalogCache,
  markCurrentModels,
  writeCatalogCache,
} from "../../extensions/providers/opencode/catalog.ts";
import { resetAuthStoreCache } from "../../extensions/providers/opencode/auth_store.ts";
import { configure, tempDir } from "./helpers.ts";

const GO_MODEL = {
  id: "glm-5.2",
  name: "GLM 5.2",
  api: { messages: { base_url: "http://mock.local/anthropic/v1" } },
  limit: { context: 200000, output: 8192 },
  capabilities: { tools: { supported: true }, reasoning: { supported: true } },
  modalities: { input: ["text", "image"], output: ["text"] },
};

const ZEN_FREE = {
  id: "zen-free",
  name: "Zen Free",
  api: { "chat-completions": { base_url: "http://mock.local/zen/v1" } },
  limit: { context: 128000, output: 4096 },
  capabilities: { tools: { supported: true }, reasoning: { supported: false } },
  cost: { text: { input: { price: 0 } } },
};

test("catalog: buildCatalog 协议映射/过滤/路由形状/免费 Zen", () => {
  configure({});
  resetAuthStoreCache();
  const result = buildCatalog(
    {
      go: [
        GO_MODEL,
        { id: "no-api", name: "No API" },
        { id: "not-chat", name: "Embedding", type: "embedding", api: { messages: { base_url: "x" } } },
      ],
      zen: [ZEN_FREE],
    },
    { go: true, zen: false },
  );

  const go = result.items.find((i) => i.provider === "opencode-go" && i.id === "glm-5.2");
  expect(go).toBeDefined();
  expect(go).toMatchObject({
    providerName: "OpenCode Go",
    contextWindow: 200000,
    reasoning: true,
    hasKey: true,
    current: false,
    input: ["text", "image"],
    meta: { protocol: "messages", maxTokens: 8192, toolsSupported: true, reasoningSupported: true },
  });
  expect(result.routes["opencode-go/glm-5.2"]).toEqual({
    model: "glm-5.2",
    baseUrl: "http://mock.local/anthropic/v1",
    wire: "anthropic-messages",
    auth: "bearer",
    credential: "opencode-go",
    sessionHeader: true,
    headers: ["user-agent: thinkingjs/1.0"],
    contextWindow: 200000,
    maxTokens: 8192,
  });

  const zen = result.items.find((i) => i.provider === "opencode" && i.id === "zen-free");
  expect(zen).toMatchObject({ providerName: "OpenCode Zen", hasKey: false, reasoning: false });
  expect(zen?.meta?.free).toBe(true);
  expect(result.routes["opencode/zen-free"]).toMatchObject({
    wire: "openai-completions",
    apiKey: "public",
    credential: "opencode",
  });

  // 被跳过的模型带原因。
  expect(result.skipped).toEqual(
    expect.arrayContaining([
      expect.objectContaining({ provider: "opencode-go", id: "no-api", reason: "no_api" }),
      expect.objectContaining({
        provider: "opencode-go",
        id: "not-chat",
        reason: "type_not_chat:embedding",
      }),
    ]),
  );

  // current 标记不修改原数组对象。
  const marked = markCurrentModels(result.items, "opencode-go/glm-5.2");
  expect(marked.find((i) => i.id === "glm-5.2")?.current).toBe(true);
  expect(marked.find((i) => i.id === "zen-free")?.current).toBe(false);
  expect(result.items.find((i) => i.id === "glm-5.2")?.current).toBe(false);
});

test("catalog: 缓存写入/读取往返、损坏/版本不符为 null、空路径为 false", () => {
  const dir = tempDir();
  const cachePath = join(dir, "nested", "models-cache.json");
  configure({ opencodeModelsCachePath: cachePath });
  expect(catalogCachePath()).toBe(cachePath);

  const built = buildCatalog({ go: [GO_MODEL], zen: [ZEN_FREE] }, { go: true, zen: true });
  expect(writeCatalogCache(built, "2026-01-02T03:04:05.000Z")).toBe(true);

  const loaded = loadCatalogCache();
  expect(loaded).not.toBeNull();
  expect(loaded?.version).toBe(CATALOG_CACHE_VERSION);
  expect(loaded?.fetchedAt).toBe("2026-01-02T03:04:05.000Z");
  expect(loaded?.items.length).toBe(2);
  expect(loaded?.routes["opencode-go/glm-5.2"]).toMatchObject({
    model: "glm-5.2",
    wire: "anthropic-messages",
    credential: "opencode-go",
    maxTokens: 8192,
  });

  // 版本不符 → null。
  writeFileSync(
    cachePath,
    JSON.stringify({ version: 99, fetchedAt: "x", items: [], routes: {} }),
    "utf8",
  );
  expect(loadCatalogCache()).toBeNull();

  // 损坏 → null。
  writeFileSync(cachePath, "{not json", "utf8");
  expect(loadCatalogCache()).toBeNull();

  // 空路径 → 读 null、写 false。
  configure({ opencodeModelsCachePath: "" });
  expect(writeCatalogCache(built, "x")).toBe(false);
  expect(loadCatalogCache()).toBeNull();
});

test("catalog: credentialStateFromAuth 读 authContent 摘要", () => {
  configure({
    opencodeAuthContent: JSON.stringify({
      "opencode-go": { type: "oauth", access: "a", refresh: "r", expires: 0 },
    }),
  });
  resetAuthStoreCache();
  expect(credentialStateFromAuth()).toEqual({ go: true, zen: false });
});
