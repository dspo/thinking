# Thinking 扩展作者指南（v0.1.0）

扩展是 Thinking 唯一的能力入口：工具、任务 phase、系统提示 section、工具/生成 wrap、signal 与宿主命令都由 TS 写成、esbuild 打包为单个 JS bundle，在每次 step 新建的 QuickJS 上下文中执行。冻结接口与语义见 `docs/spec/extensions.md`，类型面见 `extensions/thinking.d.ts`。

## 1. 最小扩展

`extensions/hello/src/index.ts`：

```ts
export default defineExtension({
  name: "hello",
  version: "0.1.0",
  descriptions: { summary: "Example extension." },
  tools: [
    {
      name: "hello",
      description: "Return a greeting.",
      parameters: {
        type: "object",
        properties: { name: { type: "string" } },
        required: ["name"],
      },
      replay: { class: "pure" },
      requires: [],
      readOnly: true,
      requiresApproval: false,
      execute: async (args, ctx) => {
        const name = String((args as { name?: unknown }).name ?? "world");
        return { output: `hello ${name} (${ctx.sessionId})` };
      },
    },
  ],
});
```

`defineExtension` 注册的对象字段（全部可选，`name`/`version` 必填）：

| 字段 | 用途 |
|---|---|
| `tasks: TaskDef[]` | `{name, version, phases: {phase: async (ctx, checkpoint) => Outcome}}`；任务由内核调度，等待/睡眠/让出都是已提交 phase |
| `tools: ToolDef[]` | 模型可调用工具；`replay.class` 决定 effect/journal 语义；`requires` 声明能力刻度；`readOnly`/`requiresApproval`/`mutatesThroughPaths` 供审批与围栏 |
| `sections: SectionDef[]` | system prompt 段（`order` 排序；render 返回 string/undefined；进入 recipe sections hash） |
| `wraps: WrapDef[]` | `target`（`generation`/`tool`）+ `hook`（`beforeRequest`/`afterResponse`/`onYield`/`afterTools`/`afterRun`/`beforeTool`/`afterTool`）；`run(ctx,payload,next)` 可 block/rewrite/defer/sleep |
| `signals: SignalDef[]` | `{name, version, schema?}`；等待 `signal:<key>`，latest-wins |
| `commands: CommandDef[]` | `{name, run(ctx,args) => {result?}}`；宿主 `invoke {session, command, args}` 调用 |
| `descriptions` | 说明元数据 |

工具返回 `{output: string | ContentBlock[], isError?: boolean, details?: unknown, structuredContent?: unknown}`。

## 2. StepCtx 与确定性环境

每次 step 是全新 QuickJS 上下文（无跨 step 全局状态），提供：

- `ctx.taskId/sessionId/phase/checkpoint/signal/session`（`session` 为只读状态快照：entries/entryOrder/docs/tasks/recipes/registry/host）
- 确定性：`ctx.now()`（虚拟时钟，step 起始为提交 ts）、`ctx.random()`（种子 PRNG）、`await ctx.sleep(ms)`；`setTimeout/clearTimeout`
- `ctx.effect(kind,args,{class?,onUncertain?})` → `{ok:true,value}|{ok:false,error,uncertain?,skipped?}`；effect key 派生 `<taskId>:<phase>:<ordinal>`；`pure/idempotent` 重放一致，`atMostOnce` 只在 intent 前发起，崩溃后未决返回 `uncertain` 不自动重试
- `ctx.appendEntry(kind,body,parent?)` / `ctx.setDoc(name,v,value)` / `ctx.emitSignal(key,name,version,value)` / `ctx.emit(type,payload)`（落 `event:<type>` custom entry 并透传宿主事件）/ `ctx.draftOp(op)` / `ctx.log(level,msg)`
- 辅助：`ctx.hash64/sha256/tag32`、`ctx.callTool(name,args)`、`ctx.toolInfo/toolPaths`、`ctx.readTextFile/listDir`、`ctx.renderRegistrySections/registryTools`、`ctx.runWraps(target,hook,payload,finalFn)`

`engine:*` 模块兼容已移植 OpenCode 代码（见 `tests/support/engine/*`）：

| 模块 | 接口 / effect |
|---|---|
| `engine:runtime` | `now() sleep(ms) setTimeout/clearTimeout createAbortController() emit(type,payload) log(level,msg) print(x)` |
| `engine:net` | `fetch({url,method?,headers?,body?,signal?})` → `net.fetch`（GET/HEAD idempotent，其它 atMostOnce；禁 https→http 降级；响应上限 16MiB） |
| `engine:crypto` | `sha256(data)` → `crypto.sha256`；`randomBytes(n)` → `crypto.randomBytes` |
| `engine:granted` | `read/write` → `granted.read/write`；`readStore/writeStore` → `granted.readStore/writeStore`（SQLite credential 表） |
| `engine:fs` | `read_file/readBytes/write_file/file_info/list_dir/create_dir/remove/absolute_path` → `fs.*` |

扩展不得假设 `process`、`require`、`fetch`、`fs`、`Buffer` 或真实墙钟/随机；OS 能力只经 `ctx.effect` 与宿主注入的 grants。沙箱（`meta.accessMode=="sandbox"`）下写盘目标必须在 `meta.writableRoots` 内，越界 `fence_denied`。

## 3. 打包与加载

```sh
bun install
bun script/build-extensions.ts   # 构建 extensions/builtin.json 列出的内建扩展
```

- 产物：`extensions/dist/<name>-<version>.js`（esbuild：es2023、iife、platform neutral）与 `extensions/dist/manifest.json`（`{name,version,sha256,file}`）；发布时作为独立 `thinking-extensions` 制品交付，消费方无需 Bun。
- 注册表加载：`HostOptions.builtinsBundlePath` 传 `manifest.json` 或其父目录；`HostOptions.extensionsDir` 可指向单 bundle 文件、单 manifest 或含 `dist/manifest.json` / `manifest.json` 的目录。sha256 不匹配 `bundle_load_error`；重复定义/工具/命令 `duplicate_extension_def`；缺失/版本不匹配 `extension_missing`/`definition_version_mismatch`。
- 热更新：`applyRegistry {extensionsDir?, builtinsBundlePath?}` 原子重建注册表；新任务/会话使用新注册表，运行中任务按 `name@version` 固定，版本迁移由任务 `upgrade`/失败闸门处理。
- 权限/审批：`approvals` 扩展按 `beforeTool` wrap 计算 `approval:<digest>`（`sha256(canonical({tool,args,paths}))` 前 32 hex）；`ask` 模式挂起等待 signal，`allow/deny` 经宿主 `approval` 命令写 `approvals` 文档与 signal；`auto` 放行并记 decision。工具可声明 `requiresApproval: true` 或 `mutatesThroughPaths(args)`。

## 4. 示例：任务/命令/section

```ts
export default defineExtension({
  name: "counter",
  version: "0.1.0",
  sections: [
    {
      name: "counter",
      order: 80,
      render: ({ session }) => `Session ${session.sessionId ?? "?"} counter extension active.`,
    },
  ],
  tasks: [
    {
      name: "count",
      version: "0.1.0",
      phases: {
        run: async (ctx, checkpoint) => {
          const start = Number((checkpoint as { start?: number } | null)?.start ?? 0);
          const value = Number(ctx.session.docs["x.counter.n"]?.value ?? start);
          ctx.setDoc("x.counter.n", 1, value + 1);
          return { kind: "done", result: { value: value + 1 } };
        },
      },
    },
  ],
  commands: [
    {
      name: "counter_get",
      run: (ctx) => ({ result: { value: ctx.session.docs["x.counter.n"]?.value ?? 0 } }),
    },
  ],
});
```

内建参考实现位于 `extensions/generation`、`extensions/tool`、`extensions/coding`、`extensions/codemode`、`extensions/subagent`、`extensions/compaction`、`extensions/reminders`、`extensions/mcp`、`extensions/providers/opencode` 与 `extensions/misc`。

## 5. 测试建议

- 纯逻辑用 Bun 单测（`bun test tests/<area>/*.test.ts`），参考 `tests/opencode/*.test.ts`、`tests/recipe/render.test.ts`、`tests/resilience/resilience.test.ts`；
- 真实 Host 集成用 CTest（mock SSE / mock console / mock MCP，无外部网络）：`tests/runtime_*.cpp`；通过 `HostOptions{buildinsBundlePath}` 或临时 `extensionsDir` 注入测试 bundle（`tests/runtime_registry_test.cpp`）；
- 确定性要求：同一日志 + 同 registry 重放输出逐字节一致（I1/I4）；不要把真实时间、真实随机或跨 step 模块状态写入结果。
