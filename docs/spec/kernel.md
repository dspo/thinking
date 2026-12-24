# 内核规格（状态机 · 任务 · 效应 · 视图）

实现位置：`src/kernel/{state,task,effect,signal,recipe,registry,view}/`。对应 plan S2。命名/ID/规范化规则见 `docs/spec/log.md` §4 与 `docs/spec/README.md` §4。

## 1. SessionState 与派生

```
SessionState {
  seq: u64
  entries: Map<EntryId, Entry>;  entryOrder: [EntryId]        // 插入序
  head: EntryId|null
  docs: Map<name, {v, value}>
  tasks: Map<taskId, TaskRecord>
  effects: Map<key, EffectRecord>   // task-scoped：仅活跃任务；终态任务迁移时退休
  signals: Map<key, SignalRecord>
  recipes: Map<recipeId, Recipe>
}
```

派生（不持久化，纯函数从 state 计算）：

- `activeTranscript(state, head)`：从 `head` 沿 `parent` 回溯到空或遇到 `reset`（reset 本身不含入上下文）；取最新 `compaction`（若有）：其 `head` 指向保留段首项，保留段之前的历史被 summary 取代（summary 作为 system/保留消息）；再按序应用 `context_edit`（见 §2）。`compaction` 之前的旧 entry 永不删除。
- `ownership(tree)`：由 `TaskRecord.owner`（null/父 taskId）与子会话的 `meta.ownerTaskId` 构成。
- `wakeState(state, now)`：见 §4.7。
- `lastSeq` 即 `seq`。

## 2. Entry 词汇与 body（v1）

模型消息：`Message = {role:"user"|"assistant"|"tool", content: string | Block[]}`；
`Block` 联合：`{type:"text",text}`、`{type:"image",data,mimeType}`、`{type:"tool_use",id,name,input}`、`{type:"tool_result",tool_use_id,content,is_error?}`、`{type:"thinking",thinking,signature?}`、`{type:"redacted_thinking",data}`、`{type:"provider_state",provider,items}`（OpenAI Responses 等原始回放状态，不参与展示/摘要）、`{type:"tool_addition",tools}` / `{type:"tool_removal",names}`（append-only 工具 delta 块，见 §6）。

| entry.kind | body 形状 | 说明 |
|---|---|---|
| `user` | `{message: Message}`（role=user；含文字/图片/引用块追加文本） | 真实用户输入（含 inbox 投递）；`meta` 类尾部消息用 `custom` 不代表用户 |
| `assistant` | `{message: Message(role=assistant), stopReason?: "end_turn"|"tool_use"|"max_tokens"|"stop_sequence"|"refusal", model?, provider?}` | 文本/思考/tool_use/provider_state 块 |
| `tool_result` | `{toolUseId, name?, content: string|Block[], isError?: boolean}` | 与 tool_use 一一对应（模型调用序） |
| `system` | `{sections:[{name,hash}], text}` | system prompt 快照（hash 与 recipe 一致；用于解释/审计） |
| `reset` | `{reason: string}` | 上下文中断点 |
| `compaction` | `{summary: string, head: EntryId, tokensBefore?: int, tokensAfter?: int}` | 唯一许可的上下文重写；head 为保留段首 entry |
| `context_edit` | `{target: EntryId, replacement?: string, omit?: boolean}` | append-only 投影期替换/省略（microcompact/裁剪）；不改旧 entry |
| `custom` | `{customType: string, data?: Json}` | 不进模型上下文；如 `thinking.reminder`、`harness` 事件、旧 custom 容忍 |
| `usage` | `{input, output, cacheRead, cacheWrite, costMicros?, contextTokens?}` | 只归因不进上下文（或按厂商 usage 记录） |

模板/校验：`user`/`assistant`/`tool_result` 的 block 类型做严格校验；`image.data` base64 字符串。

## 3. 文档（v1 核心）与写入方

| name | 形状 | 写入方 |
|---|---|---|
| `meta` | `{sessionId, title, cwd, writableRoots:[abs], accessMode:"full"|"sandbox", approvalMode:"auto"|"ask", createdAt, parent?:<sessionId>, forkedFrom?:<entryId|null>, ownerTaskId?:<taskId>, archived?:bool}` | host/命令/框架 |
| `agent` | `{provider, model, effort:"off"|"low"|"medium"|"high"|"max", contextWindow?, maxOutputTokens?, extensions:[{name,version}], grants?:{...}}` | host 命令/扩展 |
| `live` | `{runId?, status:"idle"|"running"|"waiting", turn?, step?, pendingGate?:{taskId,tool,args,key}, tools:[{callId,name,status:"running"|"waiting"|"done"|"error",waitingOn?}], runFailure?:<enum>, compaction?:{...guard}}` | generation/tool/approvals 扩展 |
| `inbox` | `[{id, kind:"prompt"|"steer"|"follow_up", content, quotes?:[Json], seq, state:"queued"|"delivered"|"withdrawn"}]` | host 命令/扩展 |
| `usage` | `{input, output, cacheRead, cacheWrite, costMicros?, contextTokens?, updatedAt}` | generation/compaction（来自 llm.stream 结果） |
| `approvals` | `{"<signalKey>": {decision:"allow"|"deny", by:"user"|"task"|"auto", at}}` | approvals/命令 |
| `prompt` | `{recipeId, sections:[{name,origin,hash}], tools:[{name,origin,hash}], missing:[...]}` | generation（解释面） |
| `textfile` | `{"<abs path>": {tag, provenance:"authored"|"restricted", seen:[lineNo], issued:[tag], snapshotRefs?:[effectKey]}}` | coding（hashline 快照出处；见 extensions.md §4） |
| `routes` | `{fetchedAt, items:[PickerModel], routes:Record<string,ModelRoute>}` | opencode provider（目录缓存替代 granted 文件） |
| `todo` | `{v:1, todos:[Todo]（散件草稿道）, groups:[{id:"g-<base36>", title, todos:[Todo]}]}`；`Todo={id:"t-<base36>", title（单行压缩）, status:"pending"|"in_progress"|"done", origin:"agent"|"user", note?, summary?, verification?, commitSubject?}` | coding `todo_write` 校验/合并写；旧形状读取时 coerce 成空计划 |

`runFailure` 枚举：`model_error | no_model | aborted | reset | interrupted | faulted | orphaned | restart_limit | turn_limit | nothing_to_answer`。

扩展私有文档：`x.<ext>.<name>`，v1。

文档编码由 `DocCatalog` 文档定义声明：核心表在 `kernel/state/doc.h` 逐文档声明 `Full`/`Delta`（`inbox` 为 `Full`，其余核心文档为 `Delta`），扩展通过 `ExtensionDefinition.documents` 声明私有文档编码；`CommitBuilder` 只按声明编码，不内置按名规则。所有文档仅保留当前值（快照 + tail 记录），不保留无读取方的 rewindable 历史。

## 4. 任务引擎

### 4.1 TaskRecord（派生视图）

```
TaskRecord { id, name, version, status, phase, checkpoint?: Json, owner: taskId|null,
             waitingOn?: [string], until?: int ms, result?: Json, error?: string, errorKind?: string,
             attempt: int, createdAt: seq, updatedAt: seq }
status ∈ pending | running | waiting | sleeping | completing | done | failed
```

`attempt` 派生 = 该 taskId 的 `start` op 次数；`createdAt` 用创建 seq 表示（确定性），不引入墙钟字段（ts 由 commit 提供）。

### 4.2 定义与注册（kernel 只见元数据）

```cpp
struct TaskDefMeta { std::string name; int versionMajor, versionMinor, versionPatch;
                     std::vector<std::string> phases; std::string extensionName; };
class TaskCatalog {  // runtime 实现；kernel 只查询
  virtual std::optional<TaskDefMeta> find(std::string_view name, Version) const = 0;
};
```

- 任务创建 op `{"op":"task","type":"create","name":"generation","version":"0.1.0","phase":"prepare","owner":null,"checkpoint"?:...}`；`version` 字符串 `MAJOR.MINOR.PATCH` 精确匹配。
- 版本闸门：重入（start）时 catalog 必须精确提供 `name@version`；否则内核提交 `fail{errorKind:"definition_version_mismatch"}`（有迁移钩子则先 `upgrade` op，见 §4.8）。
- 迁移钩子：catalog 可提供 `migrate(name, from, to, checkpoint) -> checkpoint|error`；重入时若定义缺失且存在迁移路径（同 name 更高版本且声明链）→ 提交 `upgrade` op（version 改新、checkpoint 迁移后）再 `start`；无路径则 fail。

### 4.3 Step 接口（kernel ↔ runtime）

```cpp
struct StepRequest { taskId, name, version, phase, attempt, checkpoint, sessionId; };
struct Outcome {                       // JS step 返回；runtime 校验后交给 kernel
  enum Kind { Done, Failed, Waiting, Sleeping, Yield } kind;
  std::optional<Json> result; std::string error; std::optional<Json> checkpoint;
  std::vector<std::string> waitingOn; int64_t until=0; std::string nextPhase;
  std::vector<Op> draftOps;            // 本次 step 通过 ctx.appendEntry/setDoc/emitSignal 累积
};
```

- 内核 `start`（提交 `task.start`）后把 `StepRequest` 交给 runtime；runtime 执行完回调 `completeStep(taskId, attempt, Outcome)`。
- 内核校验：phase 名属于定义；`Waiting` 的 waitingOn 非空；`Sleeping.until` 为整数；`Yield.nextPhase` 可省略（保持当前 phase）或属于定义。
- 一次提交的 op 顺序固定为：`draftOps`（entry/doc/signal，按调用序）→ `effect result` ops（若该 step 有刚落定的 effect 结果，直接随 outcome 提交）→ `task` 迁移 op。要么全成，要么不写。
- `Yield{commit?}` = 任务回到 `pending`（`requeue` op）并带新 phase/checkpoint，调度器下一拍继续。`Done`：若该任务仍有未终态所有物 → `completing`（记 result），全部终态后由内核提交 `done`；否则直接 `done`。`Failed{error}`：先自底向上中止所有未终态所有物，再 `fail`。`Waiting`/`Sleeping` 同 commit 写 task 迁移。
- 运行中崩溃恢复：打开会话后，任何 `running` 任务按「派生为待运行」处理（不改日志）：调度器直接提交新的 `start`（attempt+1）后重入当前 phase；`completeStep` 对过期 attempt 拒绝（`stale_attempt`，丢弃回调）。

### 4.4 等待（waitingOn）与唤醒

`waitingOn` 数组，字符串语法（全部满足才就绪；任一存在不满足即继续等）：

| 语法 | 满足条件 |
|---|---|
| `signal:<key>` | state.signals 中存在 `key`（值任意，含先前已写入的） |
| `task:<taskId>` | 目标任务状态 ∈ {done, failed} |
| `session:<sessionId>` | 宿主查询子会话根任务终态（由 runtime/host 回调 `isSessionTerminal` 提供；跨会话等待仅用于 subagent） |

- 就绪判定在每次 commit 之后（以及 scheduler pump 时）重算：满足 → 提交 `requeue`（`waiting→pending`，checkpoint 不变）；若 `requeue` 与满足条件同一 commit 内？不允许：由调度器下一次提交写，保证 op 顺序简单。
- `sleeping{until}`：`now >= until` 时调度器提交 `requeue`。`now` 由宿主 `advanceClock(nowMs)`/定时器驱动，测试可注入时钟。
- 信号写入：扩展/host 通过 `emitSignal(key,name,version,value)` 进 draftOps 或直接提交；同一 commit 多个 signal 按序。
- 审批 key 约定：`approval:<digest>`，digest = `sha256(canonical({"tool":<name>,"args":<args>,"paths":<sorted mutation paths or []>}))` 十六进制前 32 位。决定写入 `approvals` 文档与 signal `{name:"approval",version:1,value:{decision:"allow"|"deny"}}`（同一 commit）。

### 4.5 调度器（确定性）

- `Scheduler::pump(runtime, nowMs)`：
  1. 先做 wake 扫描（§4.4）：对新满足的 waiting/sleeping 提交 `requeue`（按 taskId 序批量一 commit 或逐个，确定性顺序 = taskId 字典序）。
  2. 收集 ready 集合：status==pending（或恢复态 running 视作 pending）且 owner 链全部非 failed/未终态？规则：owner 父任务处于 `failed/done` 时子任务不再调度? 子任务由父子任务自己管理：owner 为 failed 时内核不自动终止子任务——abort 时已级联；孤儿任务（owner 不存在）按 root 处理。对 owner 仍存活（pending/running/waiting/sleeping/completing）的 pending 任务按 **创建序（taskId 字典序等价于 seq+i）** 排序，最多 `maxParallel`（HostOptions，默认 8）个同时在跑；依次 `start` + 分发 StepRequest。
  3. `locks`：任务 create 可带 `locks:["path:<abs>","tool"]` 等字符串；同一时刻不得有两个 running 任务持有相同 lock（ready 选择时跳过被占 lock 的任务，后续任务可越过它取用其它不冲突锁的任务——保持创建序扫描）。不同任务 tryLock 原子在 kernel 内完成。
- 同一 session 的 commit 串行；调度决策仅依赖 state + nowMs（确定性重放相同）。
- 关闭：`Host::shutdown` 停止新调度、取消在跑 step（grace ≤ 2s），把未完成 running 任务留作恢复态（不写 fail）；除非调用方显式 abort。

### 4.6 所有权与 abort

- 子任务：`create.owner = parentTaskId`；子会话：父任务 create 时 checkpoint 记录 childSessionId，或子会话 `meta.ownerTaskId = parentTaskId`（Host 维护索引）。
- `abortTask(taskId)`（host 命令 `abort` 或父任务 yield abort）：自底向上（后序）遍历子树：
  - 对 `pending/waiting/sleeping`：提交 `fail{error:"aborted", errorKind:"aborted"}`。
  - 对 `running`：调用 `runtime.cancelStep(taskId, attempt)`（触发 JS AbortSignal）；等待其 `completeStep` 或 2s 宽限；随后提交 `fail{aborted}`（若 step 已返回 Done 且该 commit 落盘，则保留其终态？规则：abort 请求后到达的 step 结果被丢弃，落 abort fail）。
  - 对 `completing`：先中止所有物，再 `fail{aborted}`。
  - 所有物中终态后，父任务最后处理。
  - 同一次 abort 可把多个 fail op 合并进一个 commit（子先父后）。
- 所有物（子任务/子会话）未终态时，任务不得为 `done`；`Failed`/abort 先中止所有物。

### 4.7 wakeState

```
active = ∃ task ∈ {pending, running}
         ∨ ∃ effect 执行在飞（runtime 报告）
         ∨ ∃ completing 任务且有活跃后代（递推）
at     = min(task.until) over sleeping tasks（仅当 !active 时给出；无则 null）
```

Host `poll` 在状态变化时向订阅者/事件队列发出 `wake` 事件 `{session, active, at}`；命令 `wakeState` 同步返回当前值。

### 4.8 Outcome 与 op 对照

| Outcome | 内核写 op |
|---|---|
| Yield{phase?,checkpoint?} | `requeue`（保留 checkpoint/phase 更新） |
| Waiting{waitingOn,checkpoint?,phase?} | `wait` |
| Sleeping{until,checkpoint?,phase?} | `sleep` |
| Done{result?} | 无所有物：`done`；有：`completing` |
| Failed{error} | 先中止所有物，再 `fail{error,errorKind:"failed"}` |

## 5. Effect journal 与重放

```
EffectRecord { key, class, kind, argsHash?/args?, intentAt?:seq, result?:{ok, value|error, uncertain?, at:seq} }
```

- key = `<taskId>:<phase>:<ordinal>`；ordinal 在该次 step 执行（每次 start 重入从 0）内按 ctx.effect 调用序递增。重入时同序调用命中同 key。
- `ctx.effect(kind,args,{class,onUncertain?})` 流程（runtime 协作）：
  1. key 计算；journal 命中 result → 直接返回（不计执行）。
  2. journal 有 intent（仅 atMostOnce）无 result → 崩溃/中断留下的未决：**不自动重试**。按 `onUncertain`（工具/调用声明，缺省 `"ask"`；仅 `atMostOnce` 有意义）：
     - `"ask"`：返回 `{ok:false, uncertain:true, key, kind}` 作为一等结果给 step（step 应把它交给模型/用户，见 D9）。
     - `"skip"`：返回 `{ok:false, skipped:true, uncertain:true}`。
     - `"retry"`：仅当效果实际声明幂等安全时允许；内核写入新 result 覆盖原 key（实现：追加 `effect result` op，同 key 后者覆盖；文档记录 `class` 校验）。若调用方在 atMostOnce 上声明 retry → 该 effect 调用返回错误（step 失败）。
  3. 无 intent/result：
     - atMostOnce：先提交 `effect intent` 独立 commit（fsync）再执行；执行完提交 `effect result` 独立 commit（fsync）并 resolve 给 step。
     - pure/idempotent：执行后提交 `effect result` commit（可与 step outcome 同批；实现可选立即提交）。
  4. 执行失败（ok:false）也作为 result 记录（错误是结果）。
- 崩溃语义：
  - 崩在 atMostOnce intent 之后、result 提交之前 → 重入见 §5.2 → uncertain。
  - 崩在 pure/idempotent 执行中 → 重入重跑（同 key）。
- 流式特效（`llm.stream`）：class=idempotent；流式增量走 live 通道不落日志；完成后 result 记录 `{ok, stopReason, blocks, usage, providerState?}`（或 error）。崩溃重试重新请求同一 recipe（字节一致）。
- effect journal 生命周期：按 `taskId:*` 属于任务；任务进入 `done`/`failed` 时在内核 `applyTask` 中退休删除，不再进入后续状态/checkpoint；大 result 值在磁盘经 blob-ref 去重存储。

## 6. Recipe 与请求渲染

Recipe op 字段见 `log.md` §3.6。生成方 = `generation` 扩展的 prepare 阶段；渲染规则（扩展实现，内核校验 hash）：

1. `contextHead`：当前上下文投影窗口的起点 entryId（compaction/reset 后更新）；`sections` 名称与顺序来自 registry（内建九段 + 扩展 sections）；每 section `hash = xxh3_64(section 文本 bytes)`；`tools` 数组固定为 run 初始工具集（cache prefix），之后变化只以 `toolDeltas`（`tool_addition`/`tool_removal` 块）追加进消息尾部。
2. `cacheBreakpoints`：`["system-end","tools-last","last-user-end"]`（按 wire 方言可调整；由 provider 扩展声明）。
3. 请求体渲染：`render(activeProjection, recipe, registrySnapshot)` → HTTP `{url, headers, body bytes}`；`bodyHash = xxh3_64(body)`。
4. 不变量 I4：任何重试/恢复重渲染必须得到同一 `bodyHash`；不同则 `recipe_bytes_mismatch`（generation 失败，不发送请求）。回归测试从 log 重算 hash 与提交 recipe 比对。

## 7. 视图协议（Host 侧 JSON 消息）

内核 `view` 模块生成快照/增量；JSON 行或 C ABI 命令同形（`runtime.md` §5）。

命令（host 请求）：
- `openView {session, cursor?:seq, window?:{max?:100,min?:50}}` → 响应 `view:{viewId, cursor:<seq>, entries:[Entry], before:<entryId|null>, docs:{name:value}, tasks:[TaskRecord], wake:{active,at}}`（窗口：取 head 向前最多 max 条，不少于 min 或到头；`before` 为窗口前一个 entry id 或 null）。只读 session 走 `openView` 不开 writable/runtime。
- `loadEarlier {view, before, count?}` → `{items:[Entry], before:<entryId|null>}`。
- `fillGap {view, fromSeq, toSeq}` → `{items:[entry/delta…]}`（缺失区间重算；实现按 commit 重放）。
- `resume {view, cursor:<lastSeq>, seen?:{...}}` → 同 `openView` 结构（断线重连；只补缺口：快照窗口 + 增量）。
- `closeView {view}`。
- `openView` 之后 host 事件流推送：`{type:"view.commit", view, seq, entries:[...新增到窗口的 entries...], before?, docs:[{name,value}], tasks:[TaskRecord 变化的], dropped?:[entryId 从窗口滑出的]}`。
- live 临时通道（D10）：`{type:"live.patch", session, runId, seq, deltas:[{target, append}], replace?:[{target, value}]}`；target 语法：`partial:<draftId>.<blockIndex>.text` / `.thinking`、`tools.<callId>.output`；≤20Hz（50ms 合并窗口）；提交前强制 flush（提交事件先入队）；不持久化、允许丢帧、不回补（下一次提交/快照校正）。`live.close` 可选。

只读视图：`openView` 在 `openReadOnly(sessionId)` 上工作，不启 runtime、不写盘（I6）。

## 8. Fork 与子会话

- `forkSession(parentId, atEntryId?)`：新建会话目录（新 UUIDv7，`header.json` 写入）；commit#1 仅一个 `doc meta`：复制父 `meta` 的 `title/cwd/writableRoots/accessMode/approvalMode`，写 `parent: parentId`、`forkedFrom: atEntryId ?? parent.head`；不复制 entries/docs/tasks。fold/视图/上下文投影沿 `meta.parent` 链只读打开父日志继承 `forkedFrom` 及之前的前缀（递归深度上限 16，父会话删除时对 fork 会话报 `parent_missing`）。新会话 provider 会话身份新生成（不复用父）。
- 子会话（subagent）：同 `forkSession` 机制但 `forkedFrom = null`（不继承历史）或 `forkedFrom = parent.head`（history-seeded）；`meta.ownerTaskId = <父会话 taskId>`；跨会话等待用 `session:<childSessionId>`（Host 提供 `isSessionTerminal`: 子会话根 generation 任务终态且无活跃任务）。
- 子会话只读查看：对子会话直接 `openView`（只读）即可，无独立镜像实现。
