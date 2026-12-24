import { describe, expect, test } from "bun:test";
import { createElement } from "react";
import { renderToString } from "ink";
import {
  asModels,
  filterModels,
  modelContextShort,
  providerForRoute,
  resolveModelArg,
} from "../../tui/src/models.ts";
import {
  applyEvent,
  applyResponse,
  createInitialState,
} from "../../tui/src/store.ts";
import { ModelPicker } from "../../tui/src/views/ModelPicker.tsx";

function stripAnsi(text: string): string {
  return text.replace(/\u001B\[[0-9;?]*[ -/]*[@-~]/g, "");
}

const models = asModels([
  {
    provider: "opencode-go",
    id: "glm-5.2",
    name: "GLM 5.2",
    providerName: "OpenCode Go",
    contextWindow: 200000,
    reasoning: true,
    hasKey: true,
    current: true,
  },
  {
    provider: "opencode",
    id: "glm-5.2",
    name: "GLM 5.2 Zen",
    providerName: "OpenCode Zen",
    contextWindow: 128000,
    reasoning: false,
    hasKey: false,
    meta: { free: true },
  },
  {
    provider: "opencode-go",
    id: "deepseek-v4.1-flash",
    name: "DeepSeek V4.1 Flash",
    providerName: "OpenCode Go",
    contextWindow: 1000000,
    reasoning: true,
    hasKey: true,
  },
  {
    provider: "opencode",
    id: "claude-sonnet",
    name: "Claude Sonnet",
    providerName: "OpenCode Zen",
    contextWindow: 500000,
    hasKey: false,
  },
]);

describe("tui model catalog helpers", () => {
  test("asModels 规范化条目并容忍缺字段/脏数据", () => {
    expect(models).toHaveLength(4);
    expect(models[0]).toMatchObject({
      provider: "opencode-go",
      id: "glm-5.2",
      routeKey: "opencode-go/glm-5.2",
      providerName: "OpenCode Go",
      contextWindow: 200000,
      reasoning: true,
      hasKey: true,
      free: false,
      current: true,
    });
    expect(models[1]?.free).toBe(true);
    const legacy = asModels([{ id: "m1" }, { provider: "p", id: "m2" }, { provider: "p" }, "bad", null]);
    expect(legacy.map((item) => item.routeKey)).toEqual(["m1", "p/m2"]);
    expect(legacy[0]?.name).toBe("m1");
    expect(asModels("bad")).toEqual([]);
  });

  test("modelContextShort 人类可读窗口", () => {
    expect(modelContextShort(1_000_000)).toBe("1M");
    expect(modelContextShort(500_000)).toBe("500k");
    expect(modelContextShort(128_000)).toBe("128k");
    expect(modelContextShort(undefined)).toBe("");
    expect(modelContextShort(0)).toBe("");
  });

  test("filterModels 多词 AND 匹配 routeKey/provider/name/id", () => {
    expect(filterModels(models, "")).toHaveLength(4);
    expect(filterModels(models, "go glm").map((item) => item.routeKey)).toEqual([
      "opencode-go/glm-5.2",
    ]);
    expect(filterModels(models, "zen").map((item) => item.routeKey)).toEqual([
      "opencode/glm-5.2",
      "opencode/claude-sonnet",
    ]);
    expect(filterModels(models, "opencode-go/deepseek").map((item) => item.id)).toEqual([
      "deepseek-v4.1-flash",
    ]);
    expect(filterModels(models, "flash v4.1")).toHaveLength(1);
    expect(filterModels(models, "不存在")).toEqual([]);
  });

  test("resolveModelArg: 空参数面板 / 精确切换 / 多匹配筛选 / 无匹配旧行为", () => {
    expect(resolveModelArg(models, "")).toEqual({ kind: "picker", filter: "" });
    expect(resolveModelArg(models, "  opencode-go/glm-5.2 ")).toEqual({
      kind: "select",
      routeKey: "opencode-go/glm-5.2",
      provider: "opencode-go",
    });
    expect(resolveModelArg(models, "DeepSeek V4.1 Flash")).toEqual({
      kind: "select",
      routeKey: "opencode-go/deepseek-v4.1-flash",
      provider: "opencode-go",
    });
    // 同 id 跨 provider（glm-5.2 在 Go 与 Zen 都存在）→ 预填筛选打开面板
    expect(resolveModelArg(models, "glm-5.2")).toEqual({
      kind: "picker",
      filter: "glm-5.2",
    });
    expect(resolveModelArg(models, "flash")).toEqual({
      kind: "picker",
      filter: "flash",
    });
    expect(resolveModelArg(models, "custom-model")).toEqual({
      kind: "raw",
      value: "custom-model",
    });
    expect(resolveModelArg([], "deepseek")).toEqual({ kind: "raw", value: "deepseek" });
    expect(providerForRoute(models, "opencode-go/glm-5.2")).toBe("opencode-go");
    expect(providerForRoute(models, "vendor/model")).toBe("vendor");
    expect(providerForRoute(models, "model")).toBe("");
  });
});

describe("tui model picker view", () => {
  test("已加载目录：展示模型、当前选择与元数据", () => {
    const out = stripAnsi(
      renderToString(
        createElement(ModelPicker, {
          models,
          currentModel: "opencode-go/glm-5.2",
          pending: false,
          loaded: true,
          ok: true,
          error: "",
          isActive: false,
          onSelect: () => {},
          onRefresh: () => {},
          onClose: () => {},
        }),
        { columns: 140 },
      ),
    );
    expect(out).toContain("选择模型 · 4 个");
    expect(out).toContain("当前：GLM 5.2（opencode-go/glm-5.2）");
    expect(out).toContain("GLM 5.2");
    expect(out).toContain("opencode-go/glm-5.2");
    expect(out).toContain("200k");
    expect(out).toContain("思考");
    expect(out).toContain("GLM 5.2 Zen");
    expect(out).toContain("免费");
    expect(out).toContain("无凭证");
    expect(out).toContain("Ctrl+R 刷新");
    expect(out).toContain("Enter 切换");
  });

  test("加载中/失败/空目录/筛选无匹配各有提示", () => {
    const base = {
      currentModel: "",
      isActive: false,
      onSelect: () => {},
      onRefresh: () => {},
      onClose: () => {},
    };
    const pendingOut = stripAnsi(
      renderToString(
        createElement(ModelPicker, {
          ...base,
          models: [],
          pending: true,
          loaded: false,
          ok: false,
          error: "",
        }),
        { columns: 120 },
      ),
    );
    expect(pendingOut).toContain("正在刷新模型目录…");
    expect(pendingOut).toContain("暂无缓存模型");

    const failOut = stripAnsi(
      renderToString(
        createElement(ModelPicker, {
          ...base,
          models,
          pending: false,
          loaded: true,
          ok: false,
          error: "models_fetch_failed",
        }),
        { columns: 120 },
      ),
    );
    expect(failOut).toContain("目录刷新失败：models_fetch_failed");
    expect(failOut).toContain("显示缓存模型");
    expect(failOut).toContain("opencode-go/glm-5.2");

    const emptyOut = stripAnsi(
      renderToString(
        createElement(ModelPicker, {
          ...base,
          models: [],
          pending: false,
          loaded: true,
          ok: true,
          error: "",
        }),
        { columns: 120 },
      ),
    );
    expect(emptyOut).toContain("目录为空");

    const filterOut = stripAnsi(
      renderToString(
        createElement(ModelPicker, {
          ...base,
          models,
          pending: false,
          loaded: true,
          ok: true,
          error: "",
          initialFilter: "flash",
        }),
        { columns: 120 },
      ),
    );
    expect(filterOut).toContain("筛选：flash");
    expect(filterOut).toContain("DeepSeek V4.1 Flash");
    expect(filterOut).not.toContain("Claude Sonnet");

    const noMatchOut = stripAnsi(
      renderToString(
        createElement(ModelPicker, {
          ...base,
          models,
          pending: false,
          loaded: true,
          ok: true,
          error: "",
          initialFilter: "zzz",
        }),
        { columns: 120 },
      ),
    );
    expect(noMatchOut).toContain("没有匹配「zzz」的模型");
  });

  test("长目录按页窗口渲染，不刷屏全部模型", () => {
    const many = Array.from({ length: 30 }, (_, index) => ({
      provider: "opencode-go",
      id: `model-${index}`,
      name: `Model ${index}`,
      providerName: "OpenCode Go",
      hasKey: true,
    }));
    const out = stripAnsi(
      renderToString(
        createElement(ModelPicker, {
          models: asModels(many),
          currentModel: "opencode-go/model-0",
          pending: false,
          loaded: true,
          ok: true,
          error: "",
          isActive: false,
          onSelect: () => {},
          onRefresh: () => {},
          onClose: () => {},
          pageSize: 10,
        }),
        { columns: 120 },
      ),
    );
    expect(out).toContain("Model 0");
    expect(out).toContain("Model 9");
    expect(out).not.toContain("Model 29");
    expect(out).toContain("1-10 / 30");
  });
});

describe("tui store model catalog lifecycle", () => {
  test("openView 重置目录，invoke catalog 置 pending，models 事件落 loaded/ok/error", () => {
    const view = {
      viewId: "v1",
      cursor: 0,
      entries: [],
      before: null,
      docs: { agent: { provider: "opencode-go", model: "opencode-go/glm-5.2" } },
      tasks: [],
      wake: { active: false, at: null },
    };
    let state = createInitialState();
    state = applyResponse(state, "openView", { id: 1, ok: true, result: view }, { session: "s1" });
    expect(state.modelsLoaded).toBe(false);
    expect(state.modelsPending).toBe(false);

    state = applyResponse(
      state,
      "invoke",
      { id: 2, ok: true, result: { ok: true } },
      { session: "s1", command: "catalog", args: {} },
    );
    expect(state.modelsPending).toBe(true);

    state = applyEvent(state, {
      type: "event",
      session: "s1",
      name: "models",
      payload: {
        ok: false,
        error: "models_fetch_failed",
        items: [{ provider: "opencode-go", id: "glm-5.2", name: "GLM 5.2" }],
      },
    });
    expect(state.modelsLoaded).toBe(true);
    expect(state.modelsPending).toBe(false);
    expect(state.modelsOk).toBe(false);
    expect(state.modelsError).toBe("models_fetch_failed");
    expect(state.models[0]?.routeKey).toBe("opencode-go/glm-5.2");

    state = applyEvent(state, {
      type: "event",
      session: "s1",
      name: "models",
      payload: { ok: true, items: models },
    });
    expect(state.modelsOk).toBe(true);
    expect(state.modelsError).toBe("");
    expect(state.models).toHaveLength(4);

    state = applyResponse(state, "openView", { id: 3, ok: true, result: view }, { session: "s2" });
    expect(state.models).toEqual([]);
    expect(state.modelsLoaded).toBe(false);
    expect(state.modelsPending).toBe(false);
    expect(state.modelsOk).toBe(false);
    expect(state.modelsError).toBe("");
  });
});
