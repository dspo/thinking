# 扩展与内建扩展规格

实现位置：`extensions/`（TS 源码）+ `src/runtime/js/`（加载/调度）。对应 plan S4。
扩展运行在 QuickJS 上下文（见 `runtime.md` §5），通过 `StepCtx` 与 `engine:*` 模块访问世界；**不得**假设进程内保留跨 step 状态。

## 1. 扩展定义与打包

```ts
// extensions/thinking.d.ts（随仓提供）
export function defineExtension(def: ExtensionDefinition): ExtensionDefinition;
export interface ExtensionDefinition {
  name: string;           // ^[a-z][a-z0-9-]*$
  version: string;        // semver MAJOR.MINOR.PATCH
  tasks?: TaskDef[];
  tools?: ToolDef[];
  sections?: SectionDef[];
  wraps?: WrapDef[];
  signals?: SignalDef[];
  commands?: CommandDef[];
  documents?: DocDef[];   // 声明扩展私有文档 x.<ext>.<name> 的持久化编码（full|delta，默认 delta）
  descriptions?: Record<string, unknown>;   // 可选文档/元数据
}
export interface TaskDef { name: string; version: string;
  phases: Record<string, (ctx: StepCtx, checkpoint: unknown) => Promise<Outcome> | Outcome>; }
export interface ToolDef { name: string; description: string; parameters: JsonSchema;
  outputSchema?: JsonSchema;
  replay: { class: "pure"|"idempotent"|"atMostOnce"; onUncertain?: "ask"|"retry"|"skip" };
  requires: ("fs.read"|"fs.write"|"process.exec"|"net"|"mcp"|"granted")[];
  readOnly?: boolean; requiresApproval?: boolean;
  mutatesThroughPaths?: (args: unknown) => string[];   // 供审批摘要/DAG（可选）
  execute(args: unknown, ctx: StepCtx): Promise<ToolResult> | ToolResult; }
export interface ToolResult { output: string | ContentBlock[]; isError?: boolean; details?: unknown; }
export interface SectionDef { name: string; order?: number; render(ctx: {session: SessionSnapshot}): string | undefined; }
export interface WrapDef { target: "generation"|"tool"; hook:
  "beforeRequest"|"afterResponse"|"onYield"|"afterTools"|"afterRun"|"beforeTool"|"afterTool";
  run(ctx: StepCtx, payload: any, next: () => any): Promise<any> | any; }
export interface SignalDef { name: string; version: number; schema?: JsonSchema; }
export interface CommandDef { name: string; run(ctx: StepCtx, args: unknown): Promise<{ result?: unknown } | void> | { result?: unknown } | void; }
export interface DocDef { name: string; encoding?: "full" | "delta"; }
```

- 构建：`script/build-extensions.ts`（Bun）用 esbuild 把 `extensions/<name>/src/index.ts` 打成单文件（目标 es2023、format iife、platform neutral；注入 `globalThis.defineExtension`）；输出 `extensions/dist/<name>-<version>.js`，sha256 写入 `extensions/dist/manifest.json`（`[{name,version,sha256,file}]`）。内建清单由同一脚本生成并随 CMake `THINKING_BUILD_EXTENSIONS` 构建；正式发布为独立 `thinking-extensions` 数据制品（`share/thinking/extensions`），消费方通过 `HostOptions.builtinsBundlePath`/`extensionsDir` 注入，不需要 Bun。
- 加载：runtime 在全新 context 里求值 bundle，收集 `defineExtension` 注册的定义；同 `name@version` 重复加载视为同 bundle（hash 必须一致）。
- `wraps` 的执行顺序：注册表顺序（内建按依赖顺序固定：approvals → reminders → 用户扩展按 name 升序）；`next()` 委托下一层。`beforeTool` 可返回 `{block: reason}`、`{rewriteArgs}`、`{sleep:{signalKey}}`、`undefined`；`beforeRequest` 可返回 `{sections?/messages?/…}`（见 generation）。
- 任务/工具/命令名唯一性：同名 `name@version` 冲突加载失败 `duplicate_extension_def`。
- 扩展私有 doc 用 `x.<ext>.<name>`；不新增核心 doc 名。

## 2. 内建扩展清单（随包，v0.1 必带）

`generation`、`tool`、`coding`、`codemode`、`subagent`、`approvals`、`compaction`、`spill`、`reminders`、`instructions`（AGENTS*.md）、`skills`、`mcp`、`providers-opencode`、`title`、`warming`、`usage`、`todo`、`structured-output`。列表在 `extensions/builtin.json` 定义并锁定顺序。

### 2.1 `generation@0.1.0`（核心 agent 循环）

状态存于 `live` 文档；根任务 `generation@0.1.0` 的 `phases`：

1. **`prepare`**（`Yield`→`request`）：
   - 若 `live.runId` 不存在/上一 run 已结束：开新 run（生成 `runId = "run-"+sha256(sessionId+":"+runStartSeq).slice(0,8)`），从 `inbox` 取首条 queued 输入（`deliver`：append `user` entry；`inbox` 中该条标 delivered）；无输入 → `Done`（启动器负责在有新输入时重新创建 generation 任务）。
   - 若已有活动 run：处理 inbox：`kind=="steer"` 在下一个请求边界前 drain（append user entry，顺序为入队序）；`follow_up` 在本 turn 结束（无 tool_use）后 drain。
   - 构造 system sections（registry sections 按 order + preamble → …；见 §3）；构建/更新 tool delta（`toolstate`：run 首个请求固定 tools 数组；之后增删只写 `tool_addition`/`tool_removal` 尾部块）；尾部 meta-user：run 首请求前追加 `<runtime-context>`（date 取 run 启动时 `ctx.now()` 渲染的日期 ISO 字符串、cwd=meta.cwd）。
   - compaction 检查（见 §2.6）：阈值触发 → 先创建并等待 `compact@0.1.0` 子任务（`Waiting{waitingOn:["task:<id>"]}`），回来后重入 `prepare`；microcompact 同步执行（追加 `context_edit` 批）。
   - 写 recipe op（`kernel.md` §6）+ `prompt` doc；`Yield{phase:"request"}`。
2. **`request`**（`Yield`→`tools` | `Yield`→`prepare` | `Done`/`Failed`）：
   - `ctx.effect("llm.stream", {wire,url,headers,body}, {class:"idempotent"})`；`body` 由 `render(projection, recipe)` 生成（§3 recipe 规则；provider 方言由 `providers-opencode`/`providers-pi` 扩展提供 `renderRoute`）。
   - **输出上限 `max_tokens`**：基准取 `x.generation.llm.maxTokens` > `agent.maxOutputTokens` > 路由 `route.maxTokens`（OpenCode 目录 `limit.output`，经 catalog→ModelRoute→cache 透传）> 缺省 `16384`；再按 pi-durable 的 `clampMaxTokensToContext` 口径收敛：`margin=max(4096, ceil(input*0.15))`，`room=contextWindow-input-margin`，若 `room<32768` 则 `room=min(32768, contextWindow-input-4096)`，最终 `min(maxTokens, max(1, room))`（无 `contextWindow` 不裁剪；`input` 估算含 entries/system/tools）。各跨 phase yield（`prepare→request`、`request→tools`、`request→prepare` 重试/overflow/follow_up、`tools→prepare`）的 checkpoint 写目标 phase 的 `effectBase = ctx.nextEffectOrdinal(target)`，防止复用旧 phase journal 键（如工具轮后误报 `no_model`）。
   - 流式期间：provider 把 `text_delta`/`thinking_delta`/`toolcall_delta` 转 `ctx.livePatch`（live 通道，D10）——由 runtime 在 `llm.stream` 执行中直发 live 补丁（target `partial:<runId>.<idx>.text|.thinking`）。
   - 返回 `{ok:true, blocks, stopReason, usage, providerState?}`：append `assistant` entry（blocks 原样，含 thinking/signature 与 provider_state）；更新 `usage` 文档（累加）；若含 `tool_use` → 进入 `tools` 阶段，否则结束 turn：
     - 检查 follow_up 队列；有 → append user entry（follow_up）并 `Yield{phase:"prepare"}`；无 → 完成：`live.status="idle"`, `live.runId=null`, 清理 in-flight；`Done`。
     - 若模型无 tool_use 且无文本（空应答）：`live.runFailure="nothing_to_answer"` 并结束。
   - 返回 `{ok:false,...}`：按 §7 分类：
     - `retryable` 且未发生 streamedOutput → 指数退避（`attempt` 派生，真实 sleep 可放 phase 中：`ctx.sleep(delay)`），重试同 recipe；超 `maxRetries=5` → `runFailure="model_error"`，`Failed`。
     - `streamedOutput=true` 且非 overflow → 不自动重试/不降级（`retry_suppressed` 事件），`runFailure="model_error"`，`Failed`。hook 可通过 `beforeRequest` wrap 显式要求 retry（最多 maxRetries）。
     - `overflow` → 触发 compaction（创建 `compact@0.1.0` 任务，`Waiting`）；失败熔断按 §2.6；成功后重入 `prepare`（compact-and-retry，即便 streamedOutput 存在也允许）。
     - `fatal` → `runFailure="model_error"`，`Failed`。
     - 模型/路由无法解析（无 provider/credential/404 no model）→ `runFailure="no_model"`。
3. **`tools`**（创建子任务后 `Waiting`→`prepare`）：
   - 为 assistant 消息中每个 `tool_use` 按模型序创建 child `tool@0.1.0` 任务（owner=本 generation 任务；checkpoint `{callId, name, args}`）；全部创建后 `Waiting{waitingOn:["task:<childId>"...]}`（全部满足）。
   - 子任务结束后重入 `tools` 阶段：按序收集结果（tool_result entry 已由 tool 任务写入）→ 检查需 drain 的 steer（在完整工具批后的模型请求边界：append user entry）→ `Yield{phase:"prepare"}`。
   - 若某 tool 失败为 `error` 也照常继续（结果 is_error）；abort 级联由 kernel 处理。
4. 取消：`ctx.signal` abort → 阶段结束 `Failed{errorKind:"aborted"}`（kernel 写 `live.runFailure="aborted"`；`live` 更新由 generation 在 `afterRun`/失败路径写）。

### 2.2 `tool@0.1.0`（单个工具调用任务）

phases：`run`（唯一 phase，可 `Waiting` 于审批 signal、可 `Yield` 回自身以重入）：
1. 读 checkpoint `{callId, name, args}` 写入 `live.tools` 状态 running。
2. 执行 `beforeTool` wraps（链）：`approvals` 可能返 `{sleep:{signalKey:"approval:<digest>"}}` → 写 `live.pendingGate={taskId,tool,args,key}` 后 `Waiting{waitingOn:["signal:"+key], checkpoint: 原 checkpoint}`；同时 `live.tools[callId].status="waiting"`。唤醒重入时**从头重跑** wraps（读 `approvals` 文档 + signal）：allow → 继续；deny → 结果 `is_error`「user denied」。
   - 审批 digest 见 `kernel.md` §4.4；`paths` 取 `tool.mutatesThroughPaths(args)` 排序（Edit 用 patch 内路径，Write 用 path，Bash 为 []）。
3. 查找工具定义（registry 快照指定的扩展 bundle），调用 `execute(args, ctx)`；其内部 `engine:*`/`ctx.effect` 自动带本任务 key（tool 任务自己的 phase `run`，ordinal 从 0 递增；重入时重跑从头，已 journal 的 effect 直接返回）。
4. `afterTool` wraps（可替换结果）。
5. `ctx.appendEntry("tool_result", {toolUseId:callId, name, content, isError})`（按模型调用序？工具任务并发时由 generation 收集排序写出更好——**约定**：tool 任务只把结果 JSON 写在自己的 checkpoint/result 并在 `tool_result` entry 中按调用序？为保持顺序，`tool@1` 任务**不**写 tool_result entry；它 `Done{result:{callId,name,content,isError,details?}}`，由 generation 在 `tools` 阶段按模型序 append `tool_result` entry。若单工具立即写也可（顺序由模型序 equals 创建序串行调度保证）。简化 v1：内核调度对同 generation 的 tool 子任务**串行**（按创建序），tool 任务直接 append `tool_result` entry 并按 live.tools 状态更新。生成器在恢复时以已存在 tool_result entry 判断，不重复。
6. 更新 `live.tools[callId]` done/error。

### 2.3 `coding`（基础文本/命令工具）

工具名与语义（沿用旧 thinking 以复用系统提示摘要；名称大小写敏感）：

| 工具 | 关键行为 |
|---|---|
| `Read` | `{path, offset?, limit?}`；`fs.read` 取文件（`offset/limit` 透传，`withTag:true` 让 C++ 侧对全文算 tag/总行数，journal 只落分片；按 `textfile` 记录 seen），输出首行 `[<abs-path>#<TAG>]` + `N:TEXT` 行号；head 连续截断 2000 行/128KiB，截断附下一 offset 提示；把展示行写入 `textfile` doc（provenance=restricted，seen 合并）；只读 |
| `Write` | `{path, content}`；`fs.write`（围栏）；`textfile` 记 authored（全部行 seen，不被后续部分展示收窄）；返回 `[<abs-path>#<TAG>]` 头 + 字节数 |
| `Edit` | `{input}` hashline patch（多 section `[path#TAG]`；PUT/CUT/MV/REM/寄存器；语法与错误面见 `src/runtime/textfile/hashline.h`）；先全部校验再原子落盘；失败不落盘并回赠当前 tag+锚点附近编号行；成功输出 `[path#newtag]` + 预览行并登记回应行 seen |
| `Ls` | `{path?, long?}`；目录条目按名排序；`long` 附 kind/size/mtime |
| `Grep` | `{pattern, path?, glob?, ignoreCase?, limit?}`；JS RegExp 逐行匹配，跳过 >512KiB 与二进制；默认 100 条上限；单行摘录 ≤512 列；输出 `path:line:content` 组；命中行登记 seen；**不**尊重 gitignore（v1） |
| `Glob` | `{pattern, path?}`；支持 `** * ?`；结果上限 1000 条 |
| `Bash` | `{command, timeoutMs?}`（默认 120000，≤600000）；`process.exec`；输出附加退出码；流式输出转 live 补丁 `tools.<callId>.output`；输出截断 2000 行/128KiB（保留头+尾，中注 `…[N lines omitted]…`）；**v1 不自动转后台**（超时杀进程组并返回 timedOut）+ 部分输出 |
| `read-image` | `{path}`；`fs.readBytes`；仅 png/jpeg/gif/webp 且 ≤2000×2000 与 ≤4.5MB base64（超限报错；v1 不做 resize）；返回 image block |
| `todo_read` | `{}`（忽略参数）；读会话 `todo` 文档并 coerce（旧 `{items}`/坏形状→空计划 `{v:1,todos:[],groups:[]}`）；与 Read 共用 hashline 编号行预览：输出 `[todo#TAG]` + `N:TEXT`（2000 行/128KiB 截断、offset 续读），展示行登记 `textfile["todo"]`（restricted/保持既有 authored）；只读 |
| `todo_write` | `{groups:[{id?, title, todos?:[{id?, title, status?, origin?, note?, summary?, verification?, commitSubject?}]}]}`；按 pi-harness `writeGroups` 语义重建 groups：已知组/条目 id 保持身份，已知条目标题保留原值（入参 title 仍需非空但不覆盖原 title，与 pi-harness `writeGroups` 一致），缺省/未知条目 id 顺序生成（`t-1`/`t-2`/…，组 `g-1`/…）新 pending；输入缺席的组内条目删除；组标题唯一；散件道 `todos` 不被触碰；已知 id 显式字段更新状态/备注/完成记录（离开 done 清旧记录，除非同 patch 重述）；单 `in_progress`（后者生效，前者降回 pending）；非法输入整批拒绝。写 `todo` doc 并登记 `textfile["todo"]` authored（全行 seen），回执 `[todo#TAG]` + `wrote N bytes` |

**hashline 快照出处（无隐藏状态）**：`textfile` 文档（kernel.md §3）记录每路径/虚拟文档（`todo`）`{tag, provenance, seen[], issued[]}`；进程内 `SnapshotStore` 按 session 隔离并从 `textfile` 文档 + journal 中 `fs.read`/`fs.write`/`fs.edit`（含 `withTag` 的全文 tag/总行数）与 `todo_write` 结果重建，不读当前磁盘内容覆盖用户读过的版本。Read 将 `offset/limit` 透传 `fs.read`（journal 只落展示分片 + 全文 tag/总行数，不重复落整文件），展示行登记 seen；Write/todo_write 登记 authored（全行 seen）。
审批：`Write/Edit/Bash/read-image?`（read-only false）在 `approvalMode=="ask"` 时需要批准；`Read/Ls/Grep/Glob` readOnly 永不需要。`requires` 刻度见工具定义。

### 2.4 `codemode`（工具 `codemode`）

- 工具 `{code: string, timeoutMs?: int}`；默认超时 10 min、上限 10 min；执行在独立 QuickJS 沙箱（runtime 的 js 沙箱模块，内存 256MiB、栈 1MiB、每 200ms interrupt 检查；deadline 到即中止；**abort 可取消**：`ctx.signal` 与 deadline 均置 VM 取消标志，25ms 步进检查排队/嵌套调用等待）。
- 沙箱内仅暴露：`tools.<name>(args)`（嵌套调用当前会话可用工具；按调用序成为该 codemode 任务下的子 journal），`text/x`（返回文本/图片块），`store(key,val)/load(key)`（会话级 JSON KV，存在 `x.codemode.store` 文档），`console.log`，`describeTool(name)`/`describeNamespace`。
- 嵌套工具调用 journal：`codemode` 任务自身 effect key 派生 `子 key = <父key>#<ordinal>`；工具调用按工具 `replay.class` 处理（atMostOnce 嵌套调用也先记 intent/再 result；崩溃时该嵌套调用 uncertain，由脚本/模型处理）。沙箱用虚拟时钟与种子随机，崩溃重试时脚本从顶部重跑，命中已 journal 的嵌套结果返回同一值；若脚本走到不同分支（同 ordinal 调用不同工具/参数）→ 报 `codemode_replay_diverged`。
- 输出：脚本 `return`/`text()` 的输出（≤ 32KiB 否则 spill）；结果 details 记调用清单 `{name,argsDigest,status,durationMs?}`（模型可见的仅输出）。工具的 `replay.class = atMostOnce`（脚本整体重放由子 journal 保证安全）。

### 2.5 `subagent`（工具 `dispatch`）

- 工具 `dispatch {task, mode?:"fresh"|"history_seeded"|"background", name?}`：创建子会话（`forkSession` 机制；fresh 不继承历史，history_seeded 继承父当前上下文前缀；`meta.ownerTaskId` 指向父工具/父 generation 下创建的 `subagent@0.1.0` 任务）。
- `subagent@0.1.0` 任务：创建子会话（在会话目录下建 `header.json` + meta doc，写父会话 `live.tools` 关联 `childSession`）→ 在子会话创建根 `generation@0.1.0` 任务（初始 inbox 输入 = task 文本）→ 父任务 `Waiting{waitingOn:["session:<childSessionId>"]}` → 子会话终态后取最后 assistant 文本作为工具结果。
- `background`：父 generation 不被阻塞的方式——工具立即返回 `{background:true, sessionId, taskId}`，子会话结果经 `session.finished` 信号写入父会话（signal key `subagent:<childSessionId>`，name `subagent`, version 1, value `{ok, text}`）；父会话可另行读取。
- 只读查看：直接对子会话 `openView`（只读）即可。

### 2.6 `compaction`（任务 `compact@0.1.0` + `prepare` 内规则调用）

常量与算法（来自 `ba25f209`，Clean Room 语义）：

```ts
AUTOCOMPACT_BUFFER_TOKENS = 13000
DEFAULT_OUTPUT_RESERVE_TOKENS = 32000
MIN_OUTPUT_RESERVE_TOKENS = 21000
OUTPUT_RESERVE_WINDOW_RATIO = 0.08
MICROCOMPACT_KEEP_RECENT_GROUPS = 5
MICROCOMPACT_THRESHOLD_RATIO = 0.9
MICROCOMPACT_THRESHOLD_BUFFER_TOKENS = 2000
MICROCOMPACT_MIN_TOKEN_SAVINGS = 256
MAX_COMPACTION_CONSECUTIVE_FAILURES = 3
RAPID_REFILL_TOOL_TURN_THRESHOLD = 3
MAX_CONSECUTIVE_RAPID_REFILLS = 3
```

- `isUsableContextUsage(usage)`：`usage != null && finite(input) && finite(cacheRead) && input+cacheRead > 0`。
- `estimateContextTokens(messages, baseline)`：chars/4 估算 + 有效 usage 基线（usage 不是门槛而是加速项；无使用量时全量 chars/4）。
- `outputReserveTokens(window, maxOutputTokens?) = min(maxOutputTokens ?? 32K, max(21K, floor(window*0.08)))`。
- `autoCompactThreshold = max(0, window - reserve - 13000)`；`reserve = max(cfg.reserveTokens ?? 0, outputReserveTokens(...))`（窗口来自 active route `contextWindow` 或 `agent.contextWindow`）。
- `microcompactThreshold(auto) = auto>0 ? max(0, min(floor(auto*0.9), auto-2000)) : 0`。
- **microcompact**：按 assistant 工具批分组（含 tool_use 的 assistant 开新组；其后连续 tool_result 归组；孤立结果自成一组）；保留最近 5 组原文；保护 `isError` 与含 image 块的结果；预计节省（各目标估算−`"[Old tool result content cleared]"` 估算）总和 < 256 tokens 则不做（全有全无）；对被清条目追加 `context_edit{target, replacement:"[Old tool result content cleared]"}`（append-only）。触发于 `prepare`（显式 `maxContextTokens` 或 `triggerRatio*window` 折算；默认 ratio 0.8? 采用旧 DEFAULT_CAPACITY_RATIO——实现时定为 0.8 并写明于测试）。
- **compact 任务**：`compact@0.1.0` 单 phase：经 `providers-opencode` 解析 OpenCode 路由（wire/url/credential 头；缺失凭证 → `no_model`）或使用 `x.generation.llm` 直连配置，按对应 wire 渲染摘要请求（同 `max_tokens` 基准 + `clampMaxTokensToContext`，`cacheBreakpoints=[]`/`cacheRetention:"none"` 不污染前缀缓存）；system=`SUMMARIZATION_SYSTEM_PROMPT`，user=旧摘要（若有）+ 待压缩转录；成功 → append `compaction` entry `{summary, head:<firstKeptEntryId>}`；失败 → `Failed`。触发条件：`estimate > autoCompactThreshold`（或 host `compact` 命令手动）。
- **熔断（run 级，状态在 `live.compaction`）**：连续失败 ≥3 → `live.compaction.disabledByFailures=true` 并 emit `compaction_disabled`；rapid-refill：上次成功压缩后工具轮数 <3 再次触发 → consecutive+1，≥3 → 熔断；下一 run 重置。熔断只停用本 run 压缩，不终止会话。
- **压缩摘要提示词（英文原文）**：

```
SUMMARIZATION_SYSTEM_PROMPT = "You compress conversations into structured summaries. Output only the requested summary."
SUMMARIZATION_PROMPT = `You are compacting a conversation so that another assistant can continue the work without the original messages. Write a structured summary using exactly these sections, in this order:

## Goal
What the user is trying to accomplish, including explicit success criteria.

## Constraints & Preferences
Rules, conventions, preferences, corrections, and environment facts that must be honored.

## Progress
### Done
Completed work with verified results.
### In Progress
Work underway and its current state.
### Blocked
Problems, errors, and open questions.

## Key Decisions
Decisions already made and their rationale (so they are not revisited).

## Next Steps
Concrete next actions, in order.

## Critical Context
Facts that would be expensive to rediscover: file paths, identifiers, commands, values, and relevant tool results.

Rules:
- Summarize only. Do not continue the conversation and do not answer the user.
- Preserve exact file paths, identifiers, commands, and numbers.
- Be concise but complete: this summary replaces the original messages.
- Omit thinking/reasoning blocks and tool-call chatter; keep conclusions and outcomes.
- If a previous summary is provided, UPDATE it instead of starting over: keep still-valid content, revise outdated facts, and merge new progress into the same sections.`
```

- 压缩后重注入：`instructions` 扩展在下一个 `prepare` 检测到 compaction 后的首个请求仍按尾部 meta-user `<harness type="project_instructions">` 重注入 AGENTS 指令（见 §3）。

### 2.7 `spill`（工具 `spill_read` + 大结果落盘）

- `DEFAULT_SPILL_MAX_INLINE_CHARS = 30000`（约 7500 tokens；可由 `agent`/扩展配置覆盖）。工具输出（或 codemode 输出）字符数超过阈值：全文经 `fs.write`（idempotent）写入 `<sessionDir>/artifacts/<sha256[:16]>.txt`，tool_result 保留前 30000 字符 + locator 行 `[output spilled to artifact <id>; use spill_read(id, offset, limit)]`；`spill_read {id, offset?, limit?}` 通过 `fs.read`（对 artifact 路径直读）返回片段。存储失败则保留原内联并标 `details.spillFailed`。

### 2.8 `reminders`（运行时提醒通道）

- 通道标签 constant `HARNESS_TAG="harness"`；提醒为一等 `custom` entry `{customType:"thinking.reminder", data:{kind:"budget"|"doom", text}}` **并且**作为尾部 user 消息追加到模型上下文：内容包 `<harness type="budget|doom">…</harness>`（消息体是字符串 user 角色；模型上下文投影把 custom 提醒渲染为尾部 user 消息；由 generation 在 prepare/drain 时按已提交提醒 entry 重建）。
- 常量：`BUDGET_REMINDER_LINES=[0.5,0.25,0.1]`、`MAX_WARNINGS_PER_TURN=3`、`DOOM_WARN_THRESHOLD=3`。
- 预算提醒（`buildBudgetReminder(remaining,window)`）英文：
  `<harness type="budget">Context budget: approximately {remaining} tokens remaining ({pct}% of window). Wrap up: deliver your conclusions from what you have; avoid starting broad new investigation.</harness>`
- doom 提醒（`buildDoomReminder(tool,streak)`）：
  `<harness type="doom">You have called {tool} with the same input {streak} times in a row. Use the existing result to take a different next step, explain the blocker, or ask the user for guidance.</harness>`
- 状态机（实现为 `generation` 的 wraps 或独立 wraps，状态存 `live.reminders`，跨重启可重建）：`budgetTriggered[]`、`doomStreak map`、`lastRealUserContent`、`lastObservedLen`、`warningsThisTurn`。
  - `afterTools`/turn-end 观测：真实用户输入（非 `<todo-list>`/`<runtime-context>`/`<harness type=` 前缀的 user 文本）变化 → 清空 budgetTriggered 与 doomStreak（re-anchor）；消息序列缩短（compaction）→ 清空 budgetTriggered（re-arm）。
  - 预算：计算 `remaining=window−estimate`；取已跌破且未触发的最深线，一次观测最多一条；写入待发队列。
  - doom：按**单调用签名** `name+":"+stableJson(args)` 统计连续批次数（同批同签名只计一次；空批清零所有 streak；断档签名清零并清 warned）；达到阈值且该签名本情节未提醒过 → emit `doom_loop{signature,streak,tool}` 事件 + 入队提醒。**不再断路**。
  - `prepare`/请求边界注入：每 turn 最多 3 条；跳过内容已在活序列的（同字节去重）；写入 custom entry（draftOps）并进入上下文尾部。
- `maxTurns` 缺省 0（不设硬顶；提醒流是收敛主约束）；`agent.maxTurns > 0` 时按旧语义在超限时 `runFailure="turn_limit"`。

### 2.9 `instructions`（AGENTS*.md 项目上下文）

- 发现：目录集合 = `meta.cwd`（project root）+ `meta.projectDirs`（`meta` 可选字段 `projectDirs?:[abs]`；host 可注入）；每目录不递归，文件名 `AGENTS*.md`（前缀 `AGENTS` 后缀 `.md`）；全路径 UTF-8 字节序排序；重复路径去重；缺失/不可读静默跳过。
- 单文件 UTF-8 字节护栏 32KiB：超限按 code unit 累计 UTF-8 字节（代理对 4 字节）截断并追加 `\n[truncated: this file exceeds the 32768 byte display cap]`。
- 作为 system section `project_context`（§3 文本，稳定顺序）并在 `prompt` 文档/recipe sections hash 中体现；每 run 快照（中途文件变更只影响后续新 run）。
- compaction 后首个 prepare 追加尾部 meta-user 公告（`<harness type="project_instructions">`）重注入指令全文（不重写 system）：

```
<harness type="project_instructions">
The conversation was just compacted; the project instructions below still apply — re-read them here.

<project_instructions path="{abs}">
{content}
</project_instructions>
…
</harness>
```

### 2.10 `skills`

- 发现：`<meta.cwd>/.agents/skills/*/SKILL.md` 与用户目录 `~/.config/thinking/skills/*/SKILL.md`（可选）；解析 front-matter `--- name: … description: … ---`（无 front-matter 用目录名）；按 name 升序。
- 每个 skill 作为 system section `skill:<name>`（order 在 project_context 之后）：文本为 `# Skill: <name>\n<description>\n\n<SKILL.md body>`（单 skill 32KiB 截断同 instructions）；skills 集合与内容每 run 快照，进 recipe sections hash。v0.1 不做按需加载（全部注入，上限：最多 32 个技能/总 128KiB——超出按 name 截断并注记）。

### 2.11 `providers-opencode`（OpenCode Go/Zen 接线）

- 已有 TS 模块（`extensions/providers/opencode/*`）作为网络/凭证/目录层；本扩展负责接线：
  - **命令**（`invoke`）：`login`（emit `login{state:"form", providers}`）、`login_select {provider}`（`startDeviceLogin`）、`login_api_key {provider, apiKey}`（`saveApiCredential` + emit success + 刷新目录/用量）、`login_cancel`（`cancelLogin`）。事件经 `ctx.emit` 作为瞬态 Host 事件发出，TUI 的 `LoginViewModel` 消费。
  - **模型目录**：`catalog.ts` 的缓存路径由 `apps` 配置改为写 `routes` 文档（或 `granted.write` 到会话目录缓存文件 `<sessionDir>/opencode-models-cache.json`；v0.1 保持 `granted` 文件路径以兼容已移植代码，路径 = sessionDir 下，Host 自动授予该文件 rw）。`refreshCatalogAndEmitModels` 用 `engine:granted`/`engine:net` 现成实现；`emit("models", …)` 作为瞬态 `models` 事件发出。
  - **路由鉴权**：`resolveRouteApiKey` / `routeWireOptions` 用于请求头构造；opencode route `auth:"bearer"`、`credential:"opencode-go"|"opencode"`、`sessionHeader:true`（`x-opencode-session: sha256(sessionPath).slice(0,32)`；新内核 sessionPath 取 `sessionId` 或会话目录路径，保持一致即可）；OAuth 凭证带 `orgId` 时附 `x-opencode-org-id: <metadata.orgID>`（OpenCode Go 推理缺该头返回 403 "Workspace selection is required"）。
  - **401 处理（`0ffd6649` #6）**：请求 401 → `ensureFresh(provider,{force:true})` 重试一次（同 body bytes）；仍 401 或刷新失败 → 标 `authExpired`，**不得降级到其它模型**（generation 终止该 run：`runFailure="model_error"` + emit `login{state:"expired", provider}`）；不影响正常 retryable 分类。
  - **Credential store**：`GrantedStore`（runtime provider）映射 `name="opencode"` → `~/.local/share/opencode/opencode.db`（或 env `OPENCODE_DB`/`THINKING_GRANTED_STORE=opencode=<path>`）；SQLite `credential` 表 schema（opencode v2）与 RMW 规则见旧 `auth_store.ts` 头注释（已在仓库中）。
  - **用量**：`refreshGoUsageAndEmit` 逻辑与 URL/头部（Bearer + `x-opencode-org-id`）保留；`opencode_usage` 作为瞬态事件发出。
  - **模型源**（可选，后续）：`~/.pi` Pi 模型目录（`pi-config`）可作为另一 provider 扩展，v0.1 不做。

### 2.12 `approvals`

- `beforeTool` wrap：条件 `meta.accessMode=="sandbox"` 且工具 `readOnly!=true`（或工具 `requiresApproval`），且 `meta.approvalMode=="ask"`，并且 `approvals[digestKey]` 不存在 → 返回 `{sleep:{signalKey}}`；写 `live.pendingGate`/`live.tools[].status="waiting"` 由 `tool` 任务/kernel 完成，gate wrap 只返回 sleep；唤醒重跑时读 `approvals[digestKey]`（allow 继续 / deny → block）。`auto` 模式下只对 `requiresApproval` 工具放行并记 `approvals[key]={decision:"allow",by:"auto"}`；`sandbox` 的围栏由 runtime 强制（`fence_denied`）。
- 审批决定到达：host 命令 `approval {session,key,decision}` → 写 `approvals` doc + signal `approval:<digest>` `{value:{decision}}`（同一 commit）。若 signal 已存在（重复点击）幂等返回 ok。
- 视图：`live.pendingGate` 给 UI 画卡片；结算事件 `approval_resolved {key, decision}`（瞬态 Host 事件）。

### 2.13 `todo`（专用工具 `todo_read` / `todo_write`，无虚拟路径）

- `Read/Write/Edit` 对 `--THINKING-TODO--` 等任何字符串都只按普通文件路径处理（不再保留虚拟路径/魔数拦截）。
- 数据模型（会话 `todo` 文档，见 kernel.md §3）：`TodoFile {v:1, todos: Todo[]（散件草稿道）, groups: TodoGroup[]}`；`TodoGroup {id:'g-<base36>', title, todos: Todo[]}`；`Todo {id:'t-<base36>', title（单行：空白压单空格），status:'pending'|'in_progress'|'done', origin:'agent'|'user', note?, summary?, verification?, commitSubject?}`；空计划 `{v:1,todos:[],groups:[]}`。读取时旧会话遗留 `{items:[...]}` 或坏形状 coerce 成空计划；合法 v1 条目缺省 status=pending / origin=agent。
- 工具只两个（coding 扩展内，prompt curated 摘要同步）：`todo_read`（`replay=pure`, readOnly, `requires: []`）与 `todo_write`（`replay=idempotent`, `requires: []`）。实现复用 hashline 读写 helper：`todo_read` 输出 `[todo#TAG]` + 编号 JSON 行并登记 `textfile["todo"]` seen（restricted）；`todo_write` 校验/合并后写 `todo` 文档并登记 authored（全行 seen），回执 `[todo#TAG]` + `wrote N bytes`；字节/tag 均按 `JSON.stringify(plan, null, 2)`。
- `todo_write` 合并语义：已知组 id 可改名/保留（未知 id 拒绝）；已知组内条目 id 保留身份、标题原值（title 入参仍须非空但不覆盖原 title）并可跨组移动，显式 status/origin/note/summary/verification/commitSubject 更新（否则保留；离开 done 清旧完成记录除非同 patch 重述）；缺省 id 生成新 pending 步骤（未知合法 id 也可作为新步骤）；输入缺席的组内条目删除；组/条目 id 与压缩后组标题必须唯一；散件道 `todos` 原样保留不被触碰；单 `in_progress` 约束（多个标记时列表中最后一个生效、其余降回 pending）；空标题/非法 status/origin/id/重复 id 或标题/非法结构整批拒绝且不改 `todo` 文档。

### 2.14 其它内建（v0.1 最小）

- `title`：会话首个 assistant 文本产出后若 `meta.title` 为空 → 取首条 user 文本前 60 字符（去换行）写 `meta.title`（不额外调模型）。
- `warming`：按需（默认关）：在 `live.usage` 后由后台任务在 TTL 90% 时重放同 recipe 的 `maxTokens=1` 预热请求（仅当 `continuationProbability×missCost − warmCost ≥ 阈值`；budget thinking 不可重放；实现可后置到 S4 末）。
- `usage`/tokenmeter：`estimateTokens(text)=ceil(len/4)`；`estimateEntryTokens` 同口径；`usage` 文档累加与 `live.contextTokens` 计算。
- `structured-output`：工具可声明 `outputSchema`，`execute` 返回 `{structuredContent}` 不经模型上下文；生成侧 `response_format/json_schema` 约束采样透传 wire（Anthropic/Pi 不支持时忽略）。
- `mcp`（v0.1 最小）：配置来自 `.agents/mcp.json`（`{mcpServers:{name:{command,args,env}|{url,headers}}}`）与用户 `~/.config/thinking/mcp.json`；stdio 子进程 JSON-RPC（initialize/tools/list/tools/call）与 HTTP（JSON-RPC POST/SSE）；工具以 `<server>__<tool>` 注册进 registry（描述取 MCP schema），调用 `ctx.effect("mcp.call", …)`；resources/sampling 可延后。

## 3. 系统提示词（九段，英文静态常量）

每 run 装配一次（快照）；输入（工具清单/环境/AGENTS 内容/skills）每 run 固定；动态内容只进尾部 meta-user。顺序：`preamble` → `tools` → `harness` → `environment` → `project_context` → `skills…` → `discipline` → `finishing` → `context-management` → `addendum`（可选 cfg/agent `systemPromptAppend`，trim 后非空才加）。空段整段省略（无工具→无 tools 段；无环境信息→无 environment 段；无 AGENTS→无 project_context 段）。段间以 `\n\n` 连接。

```
PREAMBLE_TEXT = "You are a thinking assistant working inside Thinking, a durable coding agent. Work with the user toward their goals in this workspace, using your own judgment along the way."

HARNESS_SECTION_TEXT = "# Harness\n\n- Your text output is rendered as GitHub-flavored markdown.\n- Prefer the dedicated tools (Ls, Grep, Glob, Read) over shell commands for listing, searching, and reading files.\n- Prefer few, information-dense steps. Before acting, consider what you will need next: fetch files you already know you'll read, and run checks you already know you'll need, in the same batch. Group independent reads together and apply writes after them, rather than interleaving read→write→read→write.\n- Reference code as `file_path:line_number`.\n- <harness type=\"…\">…</harness> blocks in messages are injected by the harness, not the user. Budget notices mean you should start wrapping up; doom notices mean your last calls repeated—take a different next step.\n- A denied tool call means the user rejected that action—adjust your approach instead of retrying it unchanged."

DISCIPLINE_SECTION_TEXT = "# Discipline\n\n- When you have enough information to act, act. Do not re-derive facts already established in the conversation, re-litigate a decision the user has already made, or narrate options you will not pursue. If you are weighing a choice, give a recommendation, not an exhaustive survey.\n- Ground claims in what you read or ran in this session, and cite code as `file_path:line`. A check counts as passed only if you executed it here.\n- Report outcomes faithfully: if tests fail, say so with the output; if a step was skipped, say that; when something is done and verified, state it plainly."

FINISHING_SECTION_TEXT = "# Finishing\n\n- When the evidence is sufficient to support a conclusion, deliver it. Do not keep expanding verification for marginal gains; mark residual uncertainty as open questions instead.\n- Do not stop while work the user asked for is still owed. If blocked, say what blocks you and deliver what you have, with the remaining gaps listed explicitly."

CONTEXT_MANAGEMENT_SECTION_TEXT = "# Context management\n\n- When the conversation grows long, some or all of the current context is summarized; the summary, with remaining unsummarized context, carries the work forward — you don't need to wrap up early because the context is long.\n- Budget notices via <harness type=\"budget\"> tell you how much context remains; treat them as a signal to converge."

PROJECT_INSTRUCTIONS_PREAMBLE_LINE = "Codebase and user instructions are shown below. Adhere to them closely; where they conflict with default behavior, they take precedence."
```

- **`tools` 段**：`# Tools\n\n` + 每工具一行 `- <name>: <summary>` + `\n\nAdditional tools may be available.`；摘要优先 curated override（见下表），否则取 `description` 首个句号前文本。无工具时整段省略。
  curated：`Read`="Read a file (numbered lines, head-contiguous truncation with a resume offset)."；`Write`="Write content to a file, overwriting it (parent dirs auto-created)."；`Edit`="Edit a file via a line-anchored hashline patch (atomic all-or-nothing write)."；`Ls`="List directory entries (sorted; long=true adds kind/size/mtime columns)."；`Grep`="Search file contents with a JS RegExp, returning file:line:content rows."；`Glob`="Find files/dirs by glob pattern (supports **, *, ?)."；`Bash`="Run a shell command via /bin/sh -c and capture stdout/stderr/exit code (per-call timeout)."；`read-image`="Read an image file into the conversation as an image content block."；`spill_read`="Retrieve the full text of a tool output that was spilled out of context."；`codemode`="Write and run a JS script that orchestrates the session's other tools."；`todo_read`="Read the conversation's shared TODO plan as a hashline-numbered JSON document."；`todo_write`="Create or restructure the shared TODO plan groups and completion records."
- **`environment` 段**：`# Environment\n\n` + `- cwd: <cwd>` / `- project root: <root>` / `- project directories:\n  - <dir>…` / `- platform: <platform>` / `- shell: <shell>`，缺省行省略，全空整段省略。数据来自 `meta` 与 HostOptions（platform/shell 由 host 注入）。
- **`project_context` 段**：`# Project instructions\n\n` + `PROJECT_INSTRUCTIONS_PREAMBLE_LINE` + 每个文件 `<project_instructions path="{abs}">\n{content}\n</project_instructions>`（按路径序；空文件列表整段省略）。
- **`addendum`**：`agent.systemPromptAppend`（可选）。

## 4. 重试分类与错误面（`resilience`）

- 常量：`DEFAULT_RETRY_POLICY = {maxRetries:5, baseDelayMs:1000, maxDelayMs:30000, jitter:true}`；退避 `min(maxDelay, base*2^attempt)` ±抖动。
- 分类（`classifyError(message,status?,errorType?,errorBody?) -> "retryable"|"overflow"|"fatal"`）：
  - 业务码表 `PROVIDER_CODE_CLASS`（按小写匹配，`errorBody` JSON 提取 `error.code/type`、`type`、`code`）：OpenAI：`insufficient_quota→fatal`、`context_length_exceeded→overflow`、`rate_limit_exceeded→retryable`、`server_error→retryable`、`invalid_api_key→fatal`、`account_deactivated→fatal`；Anthropic：`overloaded_error/rate_limit_error/api_error→retryable`、`authentication_error/permission_error/not_found_error→fatal`；Z.AI：`1308→fatal`。
  - 业务码优先于 HTTP 状态（如 `insufficient_quota` 即使 429 仍 fatal；`context_length_exceeded` 即使 400 仍 overflow）。
  - overflow 文案正则兜底：`context[ _-]?(window|length)`、`maximum context`、`prompt is too long`、`prompt[ _-]too[ _-]long`、`context length exceeded`、`token limit (exceeded|reached)`、`too many tokens`、`\bcontext\b[^.]{0,40}\b(exceed(ed|s)?|limit|too long|overflow)\b` 等（大小写不敏感）。
  - 状态：408/409/425/429/500/502/503/504 及网络错误 → retryable；其余 4xx → fatal（未知业务码忽略）。
  - `streamedOutput`：本次尝试已流出任一非空 `text_delta`/`thinking_delta`/`toolcall_delta` 或 `toolcall_start` → 已提交输出标记；此时 retryable 错误默认**不重试、不降级**（`retry_suppressed` 事件；错误带 `streamedOutput:true`；消息前加 `STREAMED_OUTPUT_NOT_RETRIED` 前缀；半截输出不落盘）；overflow 例外仍走 compact-and-retry；wrap 显式 `{action:"retry"}` 可覆盖（受 maxRetries 约束）。
- 401 对 opencode：强制 refresh+同 body 重试一次；仍失败按 fatal，不降级（§2.11）。

## 5. 视图/扩展事件落盘约定

`ctx.emit(type, payload)` 是**瞬态宿主事件**：不写 transcript entry，直接推入 Host 事件队列 `{type:"event", session, name:type, payload}`（TUI 经 `Host::poll` 消费）。已移植代码的事件名保留：`login`、`models`、`opencode_usage`、`doom_loop`、`compaction_disabled`、`retry_suppressed`、`approval_resolved`、`authExpired`。大 payload 不再永久堆积在会话转录/快照中。
