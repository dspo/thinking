# Thinking —— C++ + QuickJS 的 durable agent kernel · 计划书

> 状态：**v0.1.0 定稿（2026-12-24）**。S1–S5 全部任务已实施并通过验收；完成态架构索引见 `docs/architecture.md`，冻结规格见 `docs/spec/`，任务状态见 `docs/tasks/README.md`，发布记录见 `CHANGELOG.md`。仓库：本地 `~/projects/dspo/thinking`，发展期直接在 `main` 上开发（无 MR 概念）。
> 定位：做一个 **C++ + QuickJS 的 durable agent kernel**——通用、独立维护；
> 实施完毕、发版后由宿主（如 `dspo/Qink` / Steer.app）以 C++ 库依赖引入。
> 在此之前自带 CLI 与 TUI（Bun + Ink 视图客户端，**单进程**：进程内经 bun:ffi 加载 C ABI 共享库 `libthinking_c`，见 §6），**在仓库内即可体验完整 agent**，不必等宿主集成。
> **实施级规格见 `docs/spec/`**（索引 `docs/spec/README.md`：现状、命令、日志/内核/运行时/扩展/TUI/测试规格）。
> **可委托任务卡见 `docs/tasks/`**（索引 `docs/tasks/README.md`：S1–S5 共 48 个任务，含目标/依赖/范围/要点/验收 + 状态表 + 委托模板）。
> 设计出处：语义对齐参考实现的公开文档与行为，实现原创（见 `README.md` 致意与 `AGENTS.md` 出处纪律）；仅在关键决策处引用。

---

## 1. 一句话与公理

> **会话 = 一条提交日志。内核 = 日志上的确定性状态机与任务树。JS 与 OS 只是可丢弃的求值器和效应执行者。视图是日志的投影。扩展是唯一的能力入口。**

五条公理（后续所有设计与验收从它们推导）：

1. **唯一提交线**：会话的全部状态变更（转录 entry、文档、任务、效应、信号、recipe）走同一个原子提交；提交返回之前，外界看不到任何东西。
2. **一切可等待的东西都是持久 task**：模型请求、工具、审批、子代理、压缩、后台命令、定时唤醒都是带版本的任务状态机；等待是已提交的 phase（`waiting`/`sleeping`），不占线程、不占 JS 上下文、不占进程。
3. **一切可展示的东西都是提交态**：视图 = 折叠日志的快照 + 增量；流式增量是叠加其上的临时通道（`live`），提交边界到来才成为不可变 entry。
4. **一切可组合的东西都是具名 extension（`name@version`）**：tools / sections / wraps / signals / tasks / namespace；会话只存名字+版本，运行时对 registry 解析；内建扩展与外部扩展同等。
5. **引擎只是可弃的求值器 + 效应执行器**：内核 C++ 不依赖 QuickJS；只有正在执行 step 的任务租一个 QuickJS 上下文；step 返回即归还；没有跨 step 存活的 JS 状态。

---

## 2. 目标分层

```
┌─ Surfaces（仓库内：CLI + TUI；仓库外：Qink / Steer.app 的 Thinking sheet）──┐
│  只说「视图协议」：快照 + 增量 + gap + live 通道；输入走宿主命令通道        │
├─ Extensions (TS → JS bundle，声明式) ────────────────────────────────────┤
│  defineExtension({ name, version, tools, sections, wraps,                 │
│                    signals, tasks, namespace })                           │
│  内建：generation / tool / coding / codemode / subagent / approvals /     │
│        compaction / spill / mcp / skills / instructions / title / warming /│
│        usage …                                                            │
├─ Kernel (C++23，确定性状态机，零 QuickJS/libuv 依赖) ─────────────────────┤
│  Log（段、提交、fsync、快照、只读游标、迁移）                               │
│  Fold（日志 → SessionState）                                               │
│  Task（定义注册、phase 机、调度、所有权、等待、wake 谓词）                   │
│  Effect（journal、重放类别、意图/结果、uncertain）                          │
│  Signal（typed & versioned）· Clock · Recipe · Registry                    │
│  View（快照 + 增量 + 窗口/gap/cursor）· Session 门面                        │
├─ Runtime (C++23 + QuickJS + libuv，可弃) ────────────────────────────────┤
│  JS 求值池（step/tool 调用、确定性 prelude）                                │
│  Effect Provider：fs / process / net / llm-stream / mcp                   │
│  ExecutionWorld 围栏（fail-closed）· Capability 刻度                        │
│  宿主通道（命令入；提交 / live / wake 出）· 时钟与定时器                      │
└───────────────────────────────────────────────────────────────────────────┘
```

**内核 / 运行时的边界**：内核不认识 QuickJS、不认识 libuv、不做 IO 副作用。内核只做状态机与存储；调度器对外产出 `StepRequest`，交给运行时执行，运行时把 `Outcome` 交回内核。运行时是事件循环的驱动者（libuv），可以随时被杀死而不丢状态。

**worker 不再属于会话**：没有 Session→Worker 亲和、没有会话表路由、没有 grace drain。只有一个按 step 租借的 QuickJS 上下文池。

---

## 3. 数据模型与存储格式（v1）

### 3.1 日志（Log）

每个会话一个目录（根目录由宿主/用户配置，默认 `<stateRoot>/sessions/<sessionId>/`）：

```
<sessionId>/
  header.json          # { format: 1, sessionId, createdAt }
  log-000001.seg       # 段文件（只追加）
  log-000002.seg
  snap-<seq>.snap      # 快照（可选多个，取最新可验证者）
```

- **段内记录**（每行一个 JSON 对象，行尾 `\n`）：
  - `{"kind":"commit","seq":N,"ts":<epoch ms>,"ops":[…],"crc":"<xxh3(canonical{seq,ts,ops})>"}`
  - 一次 `appendCommit` = 单次 `write()` 写完一整行 + `fsync`（或 group commit 合并多次提交为一次写 + 一次 fsync；每行仍各自完整）。
- **读取**：顺序扫段；任意行 `crc` 校验失败或末尾撕裂（无换行/截断）→ **只读打开**视作日志终点（不修盘）；**可写打开**把撕裂尾部截断到最后一个有效提交后追加。
- **快照**：`snap-<seq>.snap` 为 `SessionState` 的规范化 JSON + `stateHash`；打开 = 最新校验通过的快照 + 折叠其后提交。快照只是加速，一切可从日志重算。`stateHash` 不符即拒绝打开（不猜测）。
- **只读游标**：`openReadOnly(session)` 绝不写盘、绝不截断、不执行迁移落盘（迁移只在内存计算）——查看、导出、子代理页签的基础。
- **版本与迁移**：`format`、每种 op、每个文档（`v`）、signal 定义（`version`）、task 定义（`version`）各自带版本整数。任何形状变更 = bump + 迁移函数 + 「打开旧数据」的迁移测试；未知版本 fail-closed，未知字段忽略。

### 3.2 提交（Commit）与 op 词汇

一个提交是一批有序 op，内核校验后原子生效。**ID 全部确定性派生**（`e-<seq>-<idx>` entry、`t-<seq>-<idx>` task、effect key 含 taskId+phase+序号），不用随机数，重放稳定。

| op | 形状 | 语义 |
|---|---|---|
| `entry` | `{kind, body, parent?}` | 追加一条不可变转录 entry；parent 缺省 = 当前 head；id 自动派生并成为新 head |
| `doc` | `{name, v, value}` | 文档整体替换（latest-wins），小对象；读取时按最新提交的该 name 折叠 |
| `task` | 见 §3.4 | 任务迁移，带前置状态 CAS 校验 |
| `effect` | 见 §3.5 | 效应意图 / 结果 |
| `signal` | `{key, name, version, value}` | 具名 typed 信号；读侧取该 key 最新值 |
| `recipe` | 见 §3.6 | 一次模型请求的 recipe（不可变，按 id 引用） |

**Entry 词汇**（转录的不可变记录）：`user` / `assistant` / `tool_result` / `system` / `reset` / `compaction`（带 `head` 指向保留段第一项）/ `context_edit`（append-only 投影期替换）/ `custom`（不进模型上下文）/ `usage`（只归因不进上下文）/ `recipe_ref`（请求时指向 recipe）。转录是自有词汇；导出见 §3.9。

### 3.3 文档（Docs，会话的横向状态）

均为 `{v: <int>, …}` 版本化信封；一份文档一份真值：

| 文档 | 形状（v1） |
|---|---|
| `meta` | `{sessionId, title, cwd, writableRoots, accessMode:"full"|"sandbox", approvalMode, createdAt, parent?, forkedFrom?}` |
| `agent` | `{model, provider, effort, extensions:[{name, version}], grants:{…}}` |
| `live` | `{runId, status:"idle"|"running"|"parked", step, tools:[{callId,name,status,waitingOn?}], pendingGate?, runFailure?}` |
| `inbox` | `[{id, kind:"steer"|"follow_up", content, seq}]` |
| `usage` | `{input, output, cacheRead, cacheWrite, cost?, contextTokens}` |
| `approvals` | `{ "<key>": {decision:"allow"|"deny", by, at} }` |
| `prompt` | `{recipeId, sections:[{name,origin,hash}], tools:[{name,origin,hash}], missing:[…]}`（装载清单/解释面，不进 wire） |

`runFailure` 为闭合枚举：`model_error | no_model | aborted | reset | interrupted | faulted | orphaned | restart_limit | turn_limit | nothing_to_answer`。

### 3.4 任务（Task）

```
TaskDef   = { name, version, phases: { <phase>: stepFn } }        // 注册在 registry，不落盘
TaskRecord= { id, name, version, status, phase, checkpoint?, owner?,
              waitingOn?: [string], wakeAt?: number, deps?: [taskId],
              result?, error?, createdAt, updatedAt }
status    ∈ pending | running | waiting | sleeping | done | failed | completing
```

- **定义**：`defineTask({ name, version, phases })`；每个 phase 是「从 checkpoint 重入」的步骤函数（`(checkpoint, ctx) → Outcome`）。
- **Outcome**：`done{result}` / `failed{error}` / `waiting{checkpoint, on:[signalKey|taskId]}` / `sleeping{checkpoint, until}` / `yield{commit, nextPhase}`。
- **重入规则**：唤醒/重启/热更新后，任务从当前 phase **顶部重跑**，读的是已提交事实（checkpoint、documents、journal、signal）；禁止依赖任务外内存。
- **所有权**：任务可拥有子任务与子会话；abort 自底向上（先撤子，等其落定，再撤己）；有未落定所有物的任务处于 `completing`，全部落定才终态；失败/中止先中止所有物。
- **等待**：`waiting{on:["approval:<digest>"]}`、`waiting{on:[taskId]}`、`sleeping{until}` 都是提交记录；不占执行资源。
- **唤醒谓词**：`wakeState(session) → {active: bool, at?: epochMs}`——存在 `running` 任务 / 在飞求值为 `active=true`；全部 `waiting`/`sleeping` 则 `active=false`，`at` = 最近 `wakeAt`。宿主用它决定关闭、退出、回收。
- **版本闸门**：运行中任务钉住 `name@version`；registry 热替换只影响新任务；旧任务重入遇到版本不匹配 → 显式迁移处理器，否则 fail-closed（`definition_version_mismatch`），绝不按新形状猜旧 checkpoint。

### 3.5 效应（Effect）与不确定性

每个 step 想碰外部世界只能经运行时桥：`ctx.effect(kind, args, replayClass)`；内核派生 `key = "<taskId>:<phase>:<ordinal>"`。

```
EffectRecord = { key, class: pure|idempotent|atMostOnce,
                 intent?: {kind, args, at}, result?: {ok, value|error, at} }
```

| 类别 | 例 | 意图与结果之间崩溃时 |
|---|---|---|
| `pure` / 只读 | read / grep / 未出流的模型请求 | 重试（无意图记录亦可） |
| `idempotent` | 带幂等键的写、幂等 HTTP | 重试（同 key 幂等） |
| `atMostOnce` | bash、破坏性写、发消息、MCP 副作用调用 | **不重试**：结果落 `effect_uncertain{key, kind}`，作为一等结果交给任务继续（模型/用户决定重试或跳过） |

- 顺序：`atMostOnce` 先提交 `intent`，执行，再提交 `result`（与继续状态同一提交或紧邻提交）。
- **模型请求**是效应，并保留「流式重试边界」：未流出可见内容前可重试/降级；已提交输出（首个非空 text/thinking/toolcall_delta 或 toolcall_start）后不自动重放（溢出例外走 compact-and-retry）。重放时请求体由 recipe 渲染、逐字节一致。
- 全部 JS 步骤（不只 codemode）运行在确定性 prelude 下：虚拟时钟 `ctx.now()`（来自已提交时间）、种子随机 `ctx.random()`（种子来自提交）、`Date`/`Math.random` 被替换、无隐式 IO；禁止模块级跨 step 可变状态。
- **`effect_uncertain` 的默认动作（D9，已决）**：扩展/工具可声明 `onUncertain: "ask" | "retry" | "skip"`，**缺省 `"ask"`**——落一等 `effect_uncertain` 结果交给模型/用户决定重试或跳过；`"retry"` 仅允许声明该效应幂等安全时使用；`"skip"` 立即以 skipped 结果继续。内核只认声明并把选择记进结果，不隐式重试 `atMostOnce`。

### 3.6 Recipe 与上下文（缓存不变量定理化）

每次模型请求落一条 `recipe` op（不可变，按 `recipeId` 引用）：

```
Recipe = { id, seq, model, effort,
           sections: [{name, hash}],            # 稳定顺序的 system sections
           tools: [{name, hash}],               # 固定数组（缓存前缀）
           toolDeltas: [...],                   # append-only tool_addition / tool_removal（不改 tools 数组）
           cacheBreakpoints: [...],             # system 末块 + 末位 tool + 末条 user/system 末块
           contextHead,                         # compaction / reset 后的起点
           registrySnapshot: [{name, version, hash}],
           bytesHash }
```

- **定理**：wire 请求体 = `render(fold(log), recipe)` 的纯函数。回归断言：从日志重算的渲染字节 hash ≡ 提交时 `bytesHash`。
- 工具增删只能走 append-only delta；运行期新增 skill/指令只追加尾部 meta-user；system sections 只在 `reset`/`compaction` 重建；`compaction` 是唯一改 `contextHead` 的 op（summary 落 entry、旧 entry 全保留）；`context_edit` 只在投影期应用、不改旧字节。
- `prompt` 文档给解释面：「这条 section/工具来自哪个扩展、哪个文件、哪版」。

### 3.7 视图协议

- **提交层**：`openView(session, {cursor?, window}) → {cursor, entries: 窗口(最新 N 条 + before), docs, tasks, recipes}`；`commits(cursor)` 逐提交增量；`resume(cursor, seen)` 只补缺口；`loadEarlier` / `fillGap`；entry 不可变、合并只增不改。
- **临时层**：`live` 字段补丁（`committed:false`，永不落日志）；提交边界到来即成为不可变 entry。**消息形状与节流（D10，已决）**：
  `{type:"live.patch", runId, seq, deltas:[{target, append}], replace?: [{target, value}]}`；
  `target` 为 `live` 文档内的稳定字段路径（如 `partial:<entryDraft>.<blockIndex>`、`tools.<callId>.output`），消费者按 `seq` 幂等应用、允许丢帧；
  运行时按 **≤20 Hz（50 ms 合并窗口）** 合帧发送，并在每次提交前强制 flush（提交消息先于后续 patch 到达）；不提供回补，下一次提交/快照自行校正。
- **只读**：只读打开日志 + 视图投影，不租 worker、不执行任务。
- 协议以 C++ 类型 `SessionView` + 可序列化 JSON 行表达；TUI 是它的第一个消费者，将来宿主（Qink）是第二个。

### 3.8 Fork 与子会话

- 子会话（subagent）= 任务拥有的独立会话（独立日志目录），ownership 记录落父会话日志；重入按 ownership 索引找到同一个孩子。
- fork = 新日志 + `parent`/`forkedFrom` 指针 + 继承前缀（只读共享到 fork 点，导出时展开为线性转录）；provider 会话身份（用于 prompt cache/会话亲和）随 fork 新建。

### 3.9 导出（Export）

- `exportTranscript(session, format)`：Markdown（人类可读转录）与 JSONL（自有结构，带 schema 版本，供机器处理/调试）；从日志只读投影，不反写在线状态。
- fork 的前缀展开走同一导出器。
- **不做任何外部 agent 的会话格式适配器**（见 §9 D7）：不是 durable agent kernel 的职责，且会绑定外部格式的演进。

---

## 4. 七条不变量（验收总纲）

| # | 不变量 | 测法 |
|---|---|---|
| I1 | **折叠确定**：同日志在任何进程折叠出逐字段相同 `SessionState`；快照 ≡ 全量折叠 | 属性测试 + 随机日志重放比对 |
| I2 | **提交原子**：任意提交点 kill -9，重开只有「上一提交或下一提交」 | 在每个提交边界注入崩溃的矩阵测试 |
| I3 | **重放安全**：随机杀进程/上下文；pure/idempotent 效应重放一致；atMostOnce 绝不自动重试、落 `effect_uncertain` | 混沌测试 + 效应账本断言 |
| I4 | **字节相等**：`render(fold(log), recipe).hash == recipe.bytesHash` | 每次请求后自动核对 + 回归套件 |
| I5 | **无隐藏状态**：step 上下文按 step 新建，无跨 step 的 JS 状态 | 每 step 后检查上下文丢弃 + 代码审查守卫 |
| I6 | **只读纯净**：`openReadOnly`/import/export 零写盘 | 文件 mtime/大小/哈希前后比对 |
| I7 | **数据即迁移**：旧格式只走迁移或 fail-closed | 每个版本一份旧数据 fixture 的迁移测试 |

---

## 5. 五个阶段（S1–S5）

> 无 MR 概念：直接在 `main` 上小步提交；阶段是**验收门**（退出条件满足才进入下一阶段）。
> 大块工作可派 subagent 在 worktree/分支中完成，主 agent 验收后合入 `main`。
> 阶段之间可以有临时不可用；但测试与构建门禁在每个阶段的退出点必须绿。

### 总览

| 阶段 | 主题 | 层 | 交付结果 |
|---|---|---|---|
| **S1** | Durable Log & Fold | kernel（C++） | 日志格式/原子提交/快照/只读打开/折叠/迁移框架 + 测试 |
| **S2** | Task Engine · Signal · Effect Journal | kernel（C++） | 任务状态机/调度/所有权/等待/wake/信号/效应重放/版本闸门 + 测试 |
| **S3** | Runtime · View · CLI · 最小 TUI | runtime（C++）+ CLI（C++）+ TUI（Bun + Ink，同进程加载 native 核心） | 可弃求值池、确定性 step 环境、效应执行器与围栏、C ABI / 宿主通道（进程内 poll + 可选 stdio）、会话门面与视图协议、新 CLI、最小 TUI（单进程 Bun + Ink）+ 混沌测试 |
| **S4** | Extensions & Agent as Tasks · 完整体验 TUI | extensions（TS）+ TUI | 扩展模型与全部内建扩展（generation/tool/coding/codemode/subagent/approvals/…）+ recipe 定理回归 + 完整 TUI 体验 |
| **S5** | 导出 · 收尾 · 发布 v0.1 | 全仓 | 会话导出、fork/只读视图、跨端构建、文档/CI、TUI 收尾、库消费指南、tag |

---

### S1 — Durable Log & Fold（内核地基）

> 实施规格：`docs/spec/log.md`、`docs/spec/testing.md` §4 S1。

**目标**：零 QuickJS 依赖的 C++23 内核库 `thinking_kernel` 把「日志 + 提交 + 折叠 + 快照 + 只读 + 迁移」做对。

**范围**
1. `src/kernel/log/`：
   - 目录布局、`header.json`、段文件、记录帧（JSON 行 + `crc`）；写入器（单写者、group commit、`write + fsync`）；撕裂尾处理（读终点 / 写截断）；损坏检测。
   - 快照写入与校验（`stateHash`）、按序选择最新可验证快照、可选段截断（先保守：只增不截，快照仅加速）。
   - `openReadOnly` 与只读游标（绝不写盘/不截断/不落盘迁移）。
   - 格式版本与迁移框架：`Migrator` 注册、按版本链升级内存态、未知版本 fail-closed。
2. `src/kernel/state/`：`SessionState` 结构与纯 `fold(records)`：
   - entries（id/parentId 树、head、不可变）、docs（latest-wins + 信封校验）、tasks（迁移 CAS）、effects journal、signals、recipes、计数器（seq）。
   - `stateHash` 的规范化 JSON 序列化（键序固定）与哈希。
3. `src/kernel/commit/`：提交构建器（收集 ops、校验、派生确定性 ID、分配 seq）与 `commit()`；并发提交的串行化。
4. op 词汇 v1 与文档 v1 形状（§3.2–§3.6 的线格式落定）。
5. CMake：根 `CMakeLists.txt`（顶层完整构建；被消费时默认只出库）+ `vcpkg.json` + `thinking::kernel` 目标（`include/thinking/…` 公开头初定）+ 测试目标（ctest）。

**验收**
- 属性测试：随机生成 op 序列 → 任意分段/快照点折叠结果逐字段一致（I1）。
- 崩溃注入：在每次提交边界模拟 kill → 重开只有完整前缀或完整提交（I2）；撕裂尾/坏 crc/改 bit 读行为符合规范。
- 只读纯净：只读打开 + migrate 计算前后目录哈希与 mtime 不变（I6）。
- 迁移：v0 fixture 打开→升级→折叠可读；未知版本拒绝（I7）。

**退出条件**：日志/折叠/快照/只读/迁移的规格与实现冻结在 `src/kernel/`；后续阶段只加不改（改则 bump 版本 + 迁移）。

---

### S2 — Task Engine · Signal · Effect Journal（内核完成）

> 实施规格：`docs/spec/kernel.md`、`docs/spec/testing.md` §4 S2。

**目标**：内核成为完整的确定性任务运行时；仍零 QuickJS/libuv 依赖——通过 `StepExecutor` 接口与外界解耦。

**范围**
1. `src/kernel/task/`：
   - `TaskDef` 注册表（`name@version`）；`TaskRecord` 与 phase 机；`Outcome` 校验与落盘（把 Outcome 翻译为 task + entry/doc/effect 的 op 批次）。
   - 调度器：ready 集合（deps 满足、owner 存活）、确定性排序（创建序/优先级）、并发上限、单步推进 `Scheduler::nextStep()` → `StepRequest`，完成后 `completeStep()`。
   - 所有权树：子任务/子会话 ownership；`abort` 自底向上；`completing` 终态；失败/中止级联；ownership 索引（重入找同一个孩子）。
   - 等待与唤醒：`waiting{on}`（signal 键/任务 id）、`sleeping{until}`、信号提交后重算 ready、`wakeState(session)`、定时唤醒接口 `advanceClock(now)`。
   - 版本闸门：任务钉 `name@version`、registry 快照替换、迁移处理器注册、`definition_version_mismatch` / `definition_missing` fail-closed。
2. `src/kernel/signal/`：`defineSignal({name, version, schema})`；`signal(key, value)` 落盘；`readSignal(key)`；等待重入语义（唤醒后从 phase 顶部重跑，读提交态决定通过与继续等）。
3. `src/kernel/effect/`：
   - `EffectRecord` 与类别（pure/idempotent/atMostOnce）；`intent` 先于执行的落盘次序；`result` 命中即返回不执行；`atMostOnce` 的 `effect_uncertain` 结果语义与 API。
   - 效应 key 派生（确定性）、journal 视图（按 key 查/按任务列）。
   - 模型请求效应对「流式重试边界」的接口留位（策略由 S4 的 generation 扩展实现）。
4. `src/kernel/recipe/`：Recipe 记录结构、校验、`contextHead`/`compaction`/`context_edit` 的折叠与投影规则、registrySnapshot 校验（渲染器在 S4 实现并由字节相等测试验收 I4）。
5. 内核测试（纯 C++，假 StepExecutor）：
   - 小状态图穷举/属性测试：所有权、abort、ready 排序、等待重入确定性。
   - 崩溃矩阵：在「意图已提交/结果未提交」「任务已 running/checkpoint 未写」等每个提交边界 kill → 重开重入符合 I2/I3。
   - `effect_uncertain`：atMostOnce 崩在中间 → 不重复执行、结果是 uncertain；pure/idempotent 重试。
   - 版本闸门；`wakeState` 真值表。

**退出条件**：用假执行器跑通「生成→工具→审批等待→信号唤醒→子任务→压缩」的完整状态机测试；内核 API 冻结。

---

### S3 — Runtime · View · CLI · 最小 TUI

> 实施规格：`docs/spec/runtime.md`、`docs/spec/tui.md`、`docs/spec/testing.md` §4 S3。

**目标**：把内核接到真实世界，并第一次能在终端里「用起来」：可弃 QuickJS 求值池 + 确定性 step 环境 + 效应执行器（含 ExecutionWorld 围栏）+ 宿主通道 + 会话门面/视图协议 + 新 CLI + 最小 TUI。

**范围**
1. `src/runtime/js/`：
   - QuickJS 上下文池：按 step 租借、用完归还/丢弃；字节码/bundle 加载（按 registrySnapshot 的 hash 取扩展）；超时/中断（InterruptHandler）、内存上限、单步 hang 检测。
   - 确定性 prelude：`ctx.now()`（虚拟时钟，取自内核提交的时间基线）、`ctx.random()`（种子来自提交）、替换 `Date`/`Math.random`、`ctx.effect()` 桥、`ctx.log/trace`、无隐式 fs/process/net。
   - step 调用协议：加载扩展导出的 phase 函数 / tool execute 函数，传（checkpoint, ctx），收 Outcome；序列化与校验；上下文释放后检查无泄漏（`JS_FreeRuntime` gc 断言）。
   - 热更新：registry 快照替换 bundle（内容寻址），运行中任务钉旧版本，由内核闸门处理重入。
2. `src/runtime/effect/`：
   - Effect Provider 接口（C++）：`fs`（在已移植的 `src/runtime/textfile/` 套件之上：hashline 编辑、fs_ops 原语、原子写）、`process`（shell exec、进程组、超时、sandbox fence）、`net`（fetch/SSE）、`llm-stream`（三 wire 解析，可复用 Qink 既有 `src/thinking/src/harness/llm/` 的自有实现）、`mcp`。
   - **ExecutionWorld 围栏**：路径白名单 fail-closed、进程/网络权限刻度。
   - 取消/追踪上下文：每 step 的 CancellationToken + TraceID 沿 provider 传递；取消 wait 不取消 work 的 API 区分。
3. `src/runtime/host/` 与 `src/runtime/clock/`：
   - 宿主通道：命令入（宿主 → 内核提交，如信号/输入）、事件出（提交通知、`live` 补丁、`wakeState`）；JSON 行协议（C++ API + 可序列化），零 Qt。
   - libuv 事件循环：驱动 `Scheduler::nextStep()` → 租上下文执行 → 完成 → 效应执行 → 提交；`wakeAt` 定时器；信号/命令入队。
4. **公开会话门面与视图协议**（`include/thinking/session.h`、`view.h`、`host.h`、`version.h`）：
   - `createSession/openSession/openReadOnly/listSessions/forkSession`（fork 完整语义在 S5 收尾）；`openView/commits/resume/loadEarlier/fillGap`、`live` 补丁通道；只读视图不启运行时。
5. CLI（`thinking_cli`）：`init/open/fold/log/show/step/chaos …`，足以驱动测试与手工排查。
6. **最小 TUI（Bun + Ink，单进程）**：见 §6 与 `docs/spec/tui.md`——Bun 进程内经 `bun:ffi` 加载 C ABI 共享库 `libthinking_c`（`runtime.md` §3），事件经 `poll()` 泵取；界面覆盖会话列表、新建/打开、发送消息、流式 Markdown、工具卡（玩具扩展）、审批卡、退出。
7. 测试：
   - 混沌：随机 kill -9（step 前后、效应意图后/结果前、提交前后）循环 N 次 → 恢复后状态与账本满足 I1–I3。
   - 确定性：同日志 + 同 registry 重放 → 相同 step 调用序列与结果。
   - 沙箱/围栏越界拒绝；只读视图零执行；Sanitizers + 泄漏断言。

**退出条件**：用一两个玩具扩展在真实 QuickJS 上跑通完整循环；TUI 能新建会话、发一条消息并看到流式输出与审批卡；混沌测试绿。

---

### S4 — Extensions & Agent as Tasks · 完整体验 TUI

> 实施规格：`docs/spec/extensions.md`、`docs/spec/tui.md`、`docs/spec/testing.md` §4 S4。

**目标**：把整个 agent 产品行为实现为扩展 + 任务定义；TUI 成为真正可用的 coding agent 界面（不必等 Qink）。

**范围**
1. **扩展模型与加载** `extensions/`：
   - `defineExtension({ name, version, tools, sections, wraps, signals, tasks, namespace })`；工具声明 `{name, parameters, outputSchema?, replay: pure|idempotent|atMostOnce, requires: [ticks], subject?, execute}`；wrap 点：`generation.beforeRequest/afterResponse/onYield/afterTools/afterRun`、`tool.beforeTool/afterTool`（可返回 block / rewrite / sleep 等 signal）。
   - registry 装配：内建随包 + 项目/用户发现（`.agents/skills/` → sections、`.agents/mcp.json` → MCP namespace 扩展、`AGENTS.md` → instructions section）+ 宿主注入；会话 `agent` 文档存 `name@version`；缺失显式 `missing`。
   - 构建：TS → JS bundle（esbuild），按内容 hash 寻址；内建清单与版本锁；发布态随包/嵌入，被消费时不要求宿主有 JS 工具链。
2. **内建扩展**：
   - `generation`：`generation@1` 任务 phases——构造请求（取 recipe、渲染、breakpoints）、发起流式效应（partial 进 `live` 临时通道）、提交 assistant entry（文本/思考/工具调用）、重试/降级/模型切换、流式重试边界、溢出走压缩重试、`onYield`/`afterRun` wraps、usage 落 `usage` 文档。
   - `tool`：`tool@1` 任务——工具批 DAG（无冲突并发、Sequential 屏障、per-file 变异锁）、执行前 wraps、效应分类与 journal、tool_result entry、结构化错误。
   - `coding`：read / write / Edit（hashline 补丁）/ bash（有界超时、进程组终止）/ grep / glob / ls / read-image；各自 `replay` 类别与 `requires` 刻度。
   - `codemode`：脚本本身是 `codemode@1` 任务；嵌套工具调用是带 key 的效应（journal 重放续跑）；仅剩 parked 调用时脚本 park；虚拟时钟/随机一致。
   - `subagent`：`subagent@1` 任务拥有子会话（独立日志）；dispatch/message/background/history-seeded（继承父前缀共享缓存）；ownership 索引重入找同一孩子；abort 级联。
   - `approvals`（权限）：`beforeTool` gate wrap——需要审批时任务 `waiting` 于 `approval:<digest>`（digest = 工具名+参数+变异路径），决定落 `approvals` 文档 + signal；重启/换版同 key 同决定；Full/Sandbox 两态 + grants 文档 + 提权请求（waiting 等管理者信号）。
   - `providers/opencode`（已先行搬运）：console（device flow / refresh / user / orgs）、auth_store（opencode v2 SQLite 凭证库 RMW、未知字段保留、ensureFresh 并发去重）、login（事件编排）、catalog（公开目录 → 路由 + 缓存 + models 事件）、usage（Go 用量）、registry、route_auth（credential 引用解析 + `x-opencode-session` 头）、login_ui（TUI 视图状态机）。
   - 其余内建：`compaction`（阈值触发/手动，summary entry + head，唯一前缀重写）、`context_edit` 投影、`spill`/`spill_read`、`tokenmeter`/`pruner`、`warming`、`title`、`mcp`、`skills`/`instructions`、`usage`、`stream-json` 修复、`structured output`（outputSchema）、`todo`（内建扩展提供会话虚拟句柄路径，经 read/write/edit 操作；不设专用工具/reminder）。
3. **Recipe 渲染器与字节相等**：
   - `render(fold(log), recipe)` 纯函数；每次请求后断言 `bytesHash` 相等（I4）；回归套件含工具增删、system 变更、compaction、retry、steering、resume、fork、模型切换场景。
   - `prompt` 文档写入与解释面。
4. **完整 TUI**：见 §6——对话、工具卡、思考块、审批/提问卡、队列与 steering、子代理只读页签、任务图/文档/recipe 检查面板、`/model /effort /compact /fork /rename /access /import /export` 等命令、用量与缓存命中状态栏。
5. **测试**：mock SSE 端到端（多轮工具循环、审批、子代理、codemode 续跑）；混沌 kill（generation 中/工具意图后/审批等待中/子代理运行中）→ 恢复续跑正确；缓存字节相等回归；权限/围栏。
6. **行为 oracle**：把 Qink 旧 thinking.js 的 69 套 ctest 可观察语义逐项在新栈重写为测试（自有代码，可直接参照）。

**退出条件**：TUI 里能完成一次真实的 coding 会话（多轮工具、审批、压缩、resume），mock SSE 端到端与字节相等回归全绿。

---

### S5 — 导出 · 收尾 · 发布 v0.1

> 实施规格：`docs/plan.md` 本节 + `docs/spec/testing.md` §4 S5。

**目标**：对外可消费的 v0.1 库 + 完整文档与跨端 CI + 会话导出 + TUI 收尾。

**范围**
1. **会话导出** `src/export/`：
   - Markdown 转录与 JSONL（自有格式 + schema 版本）；从日志只读投影、不反写；导出确定性（同日志同输出）；TUI 的 `/export` 接上。
2. **会话门面收尾**：多会话索引（标题、cwd、模型、时间）；`fork`（新日志 + 父指针 + 共享前缀）与子会话只读视图；视图协议性质测试（窗口/缺口/断线/并发写入下只增不改、id 稳定、无重复）。
3. **库消费指南**（`docs/consumption.md`）：
   - `find_package(thinking CONFIG)` 与 FetchContent 两种方式；目标 `thinking::kernel` / `thinking::runtime`；`THINKING_BUILD_{CLI,TESTS,EXTENSIONS,TUI}` 被消费时默认 OFF。
   - 宿主注入项：会话根目录、扩展搜索路径（含内建 bundle 路径）、模型凭据（宿主注入，库不拥有密钥存储）、时钟。
   - 依赖复用策略：`find_package` 优先，缺才 FetchContent；第三方以 PRIVATE 方式链入并正确 export，避免与宿主的 libuv/simdjson/xxhash/curl target 冲突。
   - 版本分层：库 semver（tag）、日志 `format` 版本、扩展/任务 `name@version`、宿主 JSON 协议版本；升级迁移矩阵。
4. **TUI 收尾**：多会话管理、导出/fork/resume、任务图与文档检查器、键位帮助与主题；可选脚本模式（`--script` 回放按键做冒烟）。
5. **工程收尾**：
   - 跨端构建与 CI 配置（macOS / Linux / Windows 11）；ASan/UBSan/TSan 构建；`ctest` 全绿（七条不变量套件）。
   - 文档：`docs/architecture.md`（= 本计划定稿）、`docs/spec/`（日志格式、任务/效应语义、扩展 API、视图协议）、`docs/extension-guide.md`、`docs/adr/`（记录决策）。
   - 许可证落盘（待负责人拍板；倾向 MIT）；README 致意参考设计并注明实现原创。
   - 打 tag `v0.1.0`。Qink 侧接入是后续独立事项（见 §7）。

**退出条件**：新仓可 `find_package` 消费；`ctest` + sanitizers + 三端构建绿；TUI 可日常使用；v0.1 tag 就绪。

---

## 6. TUI（Bun + Ink）

**定位**：仓库内的第一消费方与体验入口，也是视图协议/宿主通道的活体验收测试——不是第二产品。
所有业务逻辑在内核/运行时/扩展；TUI 只做「渲染视图协议 + 发送命令」两件事。

### 6.1 选型分析（记录）

| 候选 | 事实 | 优点 | 代价/风险 |
|---|---|---|---|
| **FTXUI**（C++） | MIT，~11k★，成熟稳定（v6.x）；C++20 | 编译期检查、体积小、与 C++ runtime 同进程直连 | 盒子靠函数手搭；无内建 Markdown，stream Markdown + 代码高亮/表格/嵌套列表全要手写；迭代慢（无热重载） |
| **RTXUI**（C++23） | MIT、FTXUI 同作者、零第三方依赖（仅 stdlib）、HTML+CSS（flexbox/grid/动画/热重载/虚拟列表/鼠标/文本选区/CJK 宽度）；`<markdown>` 内建；800+ 测试 + fuzz + ASan/UBSan；跨 macOS/Linux/Windows | 布局与样式能力最强、开发体验最好、仍是 C++、可与 runtime 同进程 | **v0.1.5（2026-11），~50★，pre-1.0**，API 可能变动，与「偏好社区认可稳定版」相悖；内建 `<markdown>` 语法有限（列表不嵌套、无删除线/任务列表、代码块无逐 token 高亮，只能整段 CSS 上色），要满足「五脏俱全的 stream Markdown」须自行扩展/改其内部 |
| **bun + Ink**（TS/React） | Ink 8.0.0 MIT，~40k★，React 19.3；已验证 Bun 1.4.5 下 `ink + react + marked + cli-highlight` 可运行；仓内已有 Bun（测试/构建） | 生态成熟稳定；React 组件模型；`<Static>` 渲染已提交条目 + 动态区渲染流式尾部，天然契合视图协议；Markdown 用 `marked` token → 自绘 Ink 组件、`cli-highlight`（highlight.js）做 ANSI 语法高亮、嵌套列表/任务列表/删除线/表格都容易；可直接复用 `extensions/providers/opencode/login_ui.ts`（同语言） | 采用**单进程**方案：Bun 进程内经 Node-API addon / bun:ffi 加载 C++ 核心（C ABI + `poll()` 事件泵，见 §6.2；stdio 通道仅留作调试）；Bun 运行期依赖（可用 `bun build --compile` 出单文件）；C++ 核心需提供可嵌入的 C ABI/事件泵 |

**结论（当前推荐，记入 §9 D8）：选 bun + Ink 作为 TUI 栈**，理由：
1. TUI 的架构角色就是「视图协议的独立消费方」——用 JSON 行 stdio 通道与 C++ 宿主解耦后，不要求它必须 C++；`thinking::runtime` 仍是纯 C++ 库，零 UI 依赖。
2. 「stream Markdown 必做、五脏俱全」是硬需求；JS Markdown 生态（marked/markdown-it + highlight.js）比 RTXUI 内建 `<markdown>` / 手写 C++ 渲染器成熟得多，能覆盖嵌套列表、任务列表、删除线、表格、未闭合围栏流式重渲染与 ANSI 高亮。
3. 成熟度符合仓库偏好：Ink 40k★ / 稳定大版本，RTXUI 仍 v0.1.x 小社区；Bun 已是仓库既有构建/测试工具，新增面小。
4. Ink `<Static>` + 动态区的模型与「提交态 = 不可变条目 / live 补丁 = 临时区」一一对应，流式更新天然不整屏闪烁；登录卡直接消费既有 `LoginViewModel` 状态机。

（保留项：若后续要求 TUI 必须与 runtime 同进程的 C++ 二进制，可退回 RTXUI 并自扩 markdown，或 FTXUI 手写渲染器；当前不选。）

### 6.2 架构与形态

- `tui/` 为 **单进程** 的 TypeScript 应用（Bun + Ink + React）：同一 OS 进程内加载 C++ 核心库（**Node-API addon（`.node`）优先，或 `bun:ffi` + 稳定 C ABI `include/thinking/c_api.h`**）；**不监听端口、不用 HTTP/WebSocket**。进程内传输与 CLI stdio 传输共用同一套 JSON 消息协议（视图 `openView/commits/resume/live`、命令 `send/steer/follow_up/approval/login…`），只是传输层不同（函数调用 vs stdin/stdout 管道；后者保留给调试/未来旁观者）。
- **C++ 核心的可嵌入形态（新约束，写进 S3 设计）**：
  - 公开 C ABI 门面 `include/thinking/c_api.h`（opaque 句柄 + JSON 消息；C++ 公开头仍是宿主直连用面，C ABI 是 Bun/N-API/FFI 用面，两者共享同一实现）。
  - 运行时不得假定自己拥有进程主事件循环：拆出 **`poll(events, max, timeoutMs=0)` 泵接口**（返回提交增量 / `live` 补丁 / `wakeState`），Bun 主线程用 `setInterval(~16–33ms)` 或按 D10 的 ≤20Hz 合帧节奏调用；命令提交为同步函数。C++ 后台线程（I/O、QuickJS step 执行、libuv 私有 loop）只向内部 MPSC 队列投递，绝不从别的线程直接回调 JS——因此不需要依赖 N-API threadsafe function 的兼容性，FFI 方案也成立。
  - 独立 C++ CLI（`thinking_cli`）仍可自己拥有主循环（libuv 驱动 poll + 定时唤醒），与嵌入模式共用内核与 runtime。
- 崩溃域：单进程下 C++/QuickJS 崩溃会带走 TUI（仅影响仓内体验工具；Qink 宿主各自进程不受影响）——接受此取舍换单进程交付。
- 打包：`bun build --compile` 出单文件 TUI 并嵌入/随附 native 库（嵌入原生库的支持需在 S3 做一次 spike 验证；不可行则同目录随附 `libthinking`，仍是单进程交付）。开发态 `bun tui/src/main.ts`。`THINKING_BUILD_TUI` 控制是否构建/打包 TUI（顶层 ON、被库消费时 OFF）。
- 渲染结构：`<Static>` 渲染已提交条目（窗口 + 加载更早 + gap）；动态区渲染 streaming 助手消息（`live.patch` → React state，≤20Hz 合帧）、Composer、审批/登录卡、状态栏；检查面板用 Ink 全屏/弹层或 `useInput` 切换。
- **Stream Markdown 必做**（「麻雀虽小五脏俱全」）：`marked`（或 markdown-it）token 流 → 自定义 Ink 组件：标题、段落、强调/粗体/删除线、行内代码、围栏代码块（`cli-highlight` / highlight.js ANSI 语法高亮；未闭合围栏流式期间按代码块渲染并随闭合补全）、有序/无序/嵌套/任务列表、引用块、链接、水平线、表格；流式增量按稳定块解析、节流合帧、不整屏闪烁重排；数学公式 / Mermaid 作为增强项（终端友好降级）。
- 依赖（均 MIT）：`ink`、`react`、`marked`（或 `markdown-it`）、`cli-highlight`；Bun 仅作运行/打包工具（MIT）。

### 6.3 界面（S3 最小 → S4 完整）

| 区域 | 内容 | 阶段 |
|---|---|---|
| 会话列表 | 新建（cwd 可选）/打开/重命名/删除；S5：export/fork | S3 / S5 |
| 转录视图 | 条目窗口（自动 load earlier、缺口提示）、**stream Markdown 增量渲染**（标题/列表/表格/行内格式/围栏代码 ANSI 高亮/引用/链接）、流式思考（live 补丁）、工具卡（参数/输出/错误）、压缩/重置分隔、`effect_uncertain` 卡（重试/跳过） | S3 基础流式渲染；S4 完整 |
| Composer | 输入框 + 发送模式（prompt / steer / follow_up）；`/model` `/effort` `/compact` `/access` `/fork` `/rename` `/export` `/quit` | S3 基础命令；S4 完整 |
| 审批/提问卡 | allow / deny；选择题；输入题（prompt-card 语义） | S3 toy；S4 完整 |
| 登录卡（opencode） | form（provider 列表 + API Key 入口）/ code（大号验证码 + 复制 + 打开验证链接 + 取消）/ success / error / cancelled / expired 六态；视图状态机 `extensions/providers/opencode/login_ui.ts`（已搬运，Ink 组件待 TUI 落地） | S4 |
| 子代理 | 名册（状态/任务）+ 只读查看页签（openReadOnly） | S4 |
| 检查面板 | 任务图（状态 / waitingOn / wakeAt / 所有权树）、文档（live/inbox/usage/approvals/prompt）、recipe 与缓存（bytesHash、cacheRead/Write） | S4 |
| 状态栏 | model/effort、run 状态、context tokens、cache 命中、`wakeState`、key 提示 | S3 基础；S4 完整 |

**键位与焦点**：Tab/Shift-Tab 切 pane；Enter 发送；Ctrl-C 取消/退出；`?` 帮助；Esc 关闭弹层。

**凭证**：TUI 适配器负责取模型凭据（env 或 `~/.pi/agent` 的 BYOK），以宿主注入方式交给库；库不存密钥。

---

## 7. 对外契约与将来的宿主接入（Qink 侧，后续独立事项）

- 公开头：`include/thinking/session.h`（会话门面）、`view.h`（视图协议）、`host.h`（命令/事件通道）、`version.h`。
- 目标：`thinking::kernel`（仅内核）、`thinking::runtime`（含 `kernel`）、`thinking::c_api`（C ABI 门面，供 TUI / FFI / N-API 加载）、`thinking_cli`（C++ CLI）；TUI 为 `tui/` 下 Bun + Ink 单进程客户端（同进程加载 C++ 核心；可选，随仓体验）。
- 运行期注入：会话根目录、扩展搜索路径、模型凭据、时钟/环境；会话目录布局是契约（§3.1）。
- 版本：库 semver tag；日志 `format`、文档 `v`、signal/task `version`、宿主协议版本分层；Qink 侧钉精确 tag 并跑消费冒烟（打开 fixture 会话、视图快照、导出转录）。
- Qink 切换（不在本仓范围）：删 `src/thinking/` 旧栈、`find_package(thinking)`、`Steer/thinking/*.qml` 改接视图协议由后续前端计划负责。

---

## 8. 仓库与工作方式

- 本地仓 `~/projects/dspo/thinking`，直接在 `main` 开发，无 MR/PR 概念；GitHub `dspo/thinking` 以后创建并仅作镜像。
- 阶段 S1–S5 是验收门；每个阶段退出条件满足后再进入下一阶段。
- 大块工作可派 subagent（独立 worktree/branch），主 agent 照单验收后合入 `main`；出处与提及纪律见 `AGENTS.md`。
- 许可证已落盘：`LICENSE`（MITNC-1.0）+ `NOTICE`（第三方依赖与致意，v0.1.0）。
- 依赖（免费商用）：quickjs-ng（MIT）、libuv（MIT）、simdjson（Apache-2.0）、xxhash（BSD-2）、libcurl（curl）、esbuild/bun（构建期/TUI 运行时）、Ink/React/marked/cli-highlight（TUI，MIT）、CMake/Ninja。

---

## 9. 已定决策与待拍板

已定：

- D1 内核 C++23、零 QuickJS/libuv 依赖；JS 可弃；CMake + Ninja + vcpkg。
- D2 日志为唯一在线存储；JSON 行 + crc + fsync；ID 确定性派生；快照可校验。
- D3 等待即已提交 phase；`wakeState` 由内核计算；abort 自底向上。
- D4 效应三类 + `effect_uncertain` 一等结果（atMostOnce 不自动重试）。
- D5 扩展 `name@version`、会话只存名字、registry 快照进 recipe。
- D6 fork = 新日志 + 父指针 + 只读共享前缀。
- D7 不做外部 agent 会话格式适配器（含 pi 会话格式）；只提供自有导出（Markdown / JSONL）。
- D8 独立仓、main 直推、无 MR；**TUI 用 bun + Ink，单进程交付：Bun 进程内经 `bun:ffi` 加载 C ABI 共享库 `libthinking_c`（`poll()` 事件泵 + JSON 消息协议）**，作为视图协议第一消费方；C++ 核心零 UI 依赖；将来 Qink 以 lib 依赖接入。
- D9 `effect_uncertain` 默认动作：扩展/工具可声明 `onUncertain: "ask" | "retry" | "skip"`，缺省 `"ask"`（一等结果交给模型/用户）；`"retry"` 须声明幂等安全；内核绝不隐式重试 `atMostOnce`（见 §3.5）。
- D10 `live` 补丁消息形状与节流：见 §3.7（`live.patch`、≤20 Hz 合帧、提交前强制 flush、允许丢帧、不回补）。
- D11 许可证：**MIT + NO CLAUDE License (MITNC-1.0)**，SPDX `LicenseRef-MITNC-1.0`（见 `LICENSE` 与 README 致意）：MIT 式宽松许可，除外 Anthropic, PBC 及其关联方（不授予任何权利、保留 TDM 权利）；无额外贡献者/生成工具署名。
- D12 快照频率与旧段截断策略：由实现按参考做法自行确定数值并记 ADR，无须事前拍板（起步保守：只增不截、快照仅加速）。
- D13 内建扩展全带：`todo`、`warming` 均做成内建扩展。

---

### 9.1 从 Steer.app thinking harness 吸收的已验优化（逐 commit 梳理，S1–S5 已落地）

> 完整逐 commit 表（47 commits）见本次会话 artifact `Steer.app/.pi/artifacts/steer-thinking-port-triage.md`。以下为写入计划的采纳结论。

- **系统提示 / 提醒 / 上下文（`ba25f209`）——全套采纳并适配**：
  - 系统提示九段：`preamble`（身份，Steer → Thinking）→ `tools`（工具摘要 curated + description 首句回落）→ `harness` → `environment`（cwd/project root/dirs/platform/shell，缺省整段省略）→ `project_context`（AGENTS*.md）→ `discipline` → `finishing` → `context-management` → `addendum`；静态英文常量、纯确定性装配，输入每 run 快照一次、不中途 refresh；system sections 进 recipe `sections` hash。
  - AGENTS*.md 发现：项目根 + 项目目录（不递归，AGENTS*.md），全路径排序，单文件 32KiB UTF-8 截断 + 声明行；缺失/不可读静默跳过；压缩后经 `<harness type="project_instructions">` 尾部重注入。
  - `<harness type="budget|doom">` 运行时提醒：非阻塞提醒流，append-only 自定义消息（可回放；同字节去重）；每 turn ≤3 条；预算线 50/25/10%（一次观测至多一条）；真实用户输入 re-anchor、compaction 后 re-arm；doom 改 warning（单调用签名 tool+stableJson(args) 连续 3 批，每情节一次），不再断路；`maxTurns` 缺省 0（opt-in），提醒流为收敛主约束。
  - compaction：`isUsableContextUsage`（input+cacheRead>0 才作基线，否则全量 chars/4）；`outputReserveTokens = min(maxOutput ?? 32K, max(21K, 8%×window))`；触发缓冲 13K；阈值 `window − reserve − buffer`；双熔断（连续失败≥3 / rapid-refill 连续≥3 → 停用本 run 压缩 + 事件，不杀会话）；microcompact 按工具批分组保最近 5 组、护 `is_error`/媒体、预计节省 <256 不动手、触发门 `min(0.9×auto, auto−2000)`。
- **LLM 栈与韧性（`229ffdfb` `bb6306e6` `fa832ed6` `548356b6` `aff9d06a` `075ba399` `6bcf6a81` `54602972` `6260b410` `ebc74733`）——移植为 runtime `llm-stream` provider 与 generation/resilience 扩展规范**：连接复用/暂停背压/确定性取消/停机门禁/禁重定向；SSE 健壮性（Flush/安全取值/refusal/content_filter/reasoning_tokens）；Error 事件携 errorBody + 业务码分类（overflow/fatal 优先 HTTP、retryable 兜底）；流级重试边界（已提交输出后不重放/不降级，overflow 例外，hook 可覆盖）；Anthropic thinking 回放（signature）；OpenAI Responses reasoning items 回放（`provider_state`）；三 wire 统一 `wire.ts`；流式工具参数预览 `previewToolArgs`。
- **codemode 取消与硬截止（`aedea2f7`）**：AbortSignal 下传引擎与嵌套 dispatch、排队预检、25ms 步进等待、缺省 deadline 10 min（显式预算不关 burst SLA）。
- **opencode（`8b491d54` `0ffd6649` `aa3de5e4`）**：后端 7 模块 + `router/effort/inflight/types` + `login_ui` 已搬运；待 port：C++ `GrantedStore`（SQLite credential 表 + `engine:granted`）与 sqlite3 依赖、401 `authExpired` 不降级重试链、登录命令面集成；Pi 模型源（`29e0d1bd` pi-config）按需延后。
- **行为语义类（设计 inbox/审批/entry 树时吸收）**：`ee5a24fd` todo 虚拟句柄；`30522c93`/`e7491846` inbox 跨 run 暂存/重排/立即发送 + 入队冻结 quotes + 审批 `control_resolved`；`a414ebc0` 审批三态；`1e033e62` entry 树 rowId/activeBranch/fork-rewind-retry-edit 语义；`9da50991` 发送即落盘先上屏、事件顺序与 entryId、quotes 冻结进 user 消息。
- **运行时注意**：`baa701d4` QuickJS class id 按 runtime 注册；`00ddbc34` crypto 跨平台后端（CommonCrypto/OpenSSL EVP；Windows 需补 CNG）。
- **不 port（⛔）**：旧 Qt/QML UI 与 ThinkingLink/host 接线（`0e88f0ce` `d2b7004d` `0c788445` `64f48a49` `9da50991` 的 UI 主体）、旧 dispatch/control/QML 面板、工具链依赖重构（`cfe55c97`）、样式/重构类（`85e3292f` `2924d27e` `3cc0416e` `1a937da5` `8c17a295` `1a918467` `a2b712c6` `2a1ee582` `4264879d` `154b7130`）、旧测试基建（`a45077d3`）与无关提交（`01a3d38d` `b9ea5395` `212e1a52`）；相关规约/边界原则已由 `9f085c6` 采用。

---

## 10. 附录：目录规划（完成态）

```
~/projects/dspo/thinking/
├─ AGENTS.md · README.md · LICENSE · vcpkg.json · CMakeLists.txt
├─ docs/                         # plan.md / architecture.md / spec/ / adr/ / consumption.md / extension-guide.md
├─ include/thinking/             # 公开头：session.h · view.h · host.h · version.h
├─ src/
│  ├─ kernel/                    # C++23，零 QuickJS/libuv
│  │  ├─ log/ state/ commit/ task/ effect/ signal/ recipe/ registry/ view/
│  ├─ runtime/                   # C++23 + QuickJS + libuv
│  │  ├─ textfile/               # 已移植：hashline 文本读写套件（hashline/fs_ops/snapshot/edit_patch/WriteAtomic）
│  │  ├─ js/ effect/ host/ clock/ loop/
│  ├─ export/                    # 会话导出（Markdown / JSONL）
│  └─ cli/                       # thinking_cli
├─ extensions/                   # TS 内建扩展（esbuild → JS bundle）
│  ├─ providers/opencode/        # 已搬运：登录/认证/目录/用量/路由鉴权 + login_ui（TUI 状态机）
│  ├─ providers/inflight.ts · providers/types.ts · router.ts · effort.ts
│  ├─ generation/ tool/ coding/ codemode/ subagent/ approvals/
│  ├─ compaction/ spill/ pruner/ tokenmeter/ warming/ title/ usage/
│  ├─ mcp/ skills/ instructions/ structured-output/ todo/
│  └─ shared/
├─ tui/                          # Bun + Ink（TS/React；单进程加载 C++ 核心，poll 事件泵）
└─ tests/                        # 单元 / 属性 / 混沌 / 字节相等 / 迁移 / mock SSE 端到端
```
