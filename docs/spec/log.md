# 日志与存储规范（单格式）

实现位置：`src/kernel/log/`、`src/kernel/state/`、`src/kernel/commit/`。对应 plan S1。

## 1. 磁盘布局

会话根目录由宿主配置（CLI 默认 `~/.local/share/thinking/sessions/`，macOS 可 `~/Library/Application Support/Thinking/sessions/`）；每会话一个目录：

```
<sessionsRoot>/<sessionId>/
  header.json          # {"format":1,"sessionId":"<uuidv7>","createdAt":<ms>}
  write.lock           # 仅可写打开期间 flock(LOCK_EX)；只读打开不碰
  log-000001.seg       # 段文件，行式 UTF-8 JSON（见 §2）
  base.json            # checkpoint 基线标记 {"seq":<seq>}（见 §5）
  snap-<seq>.snap      # checkpoint/快照（单份，见 §5）
  blobs/<hash>         # 内容寻址大值 blob（见 §2.1）
```

- `header.json` 用 `writeAtomic`（同目录临时文件 + fsync + rename）写入；`format` 是日志记录编码版本（当前 1）。
- 段文件编号 6 位零填充，从 1 递增；默认单段上限 64 MiB（`log.segmentBytes` 可配），超过后新开下一段（新提交不得跨段）。只读打开按编号顺序扫所有段。
- 会话目录只在 `createSession` 时创建；其他路径**不得创建占位会话**。

## 2. 记录帧（commit 行）

每个提交 = 一行 canonical JSON + `\n`：

```json
{"kind":"commit","seq":7,"ts":1766400000000,"ops":[...],"crc":"<16hex>"}
```

- `seq` 从 1 起严格 +1；`ts` 毫秒整数；`crc = xxh3_64(canonical({"seq":<seq>,"ts":<ts>,"ops":<ops>}))`。
- 写：整行一次写（循环写满）+ `fsync`。**提交返回前必须落盘 fsync**；实现 group commit：并发提交排队，一次 `write + fsync` 写多行（每行仍完整独立），等待者全部在 fsync 后返回。单写者由 `write.lock` 保证。
- 读：逐行校验 JSON、`crc`、`seq` 连续。
  - **尾部撕裂**（最后一行无换行/JSON 不完整/crc 错，且其后无有效行）：只读打开视作日志终点（不修盘）；可写打开把文件截断到最后一个有效提交的末尾后再追加（截断动作写一条 warn 日志，不算提交）。
  - **中间损坏**（无效行之后还有非空数据）：可写打开失败 `log_corrupt{seq?}`；只读打开在首个无效行停止（不猜测后续）。
  - 空行非法；非 `kind:"commit"` 的行非法（快照在单独文件）。

### 2.1 大值 blob 与日志/快照编码

- `BlobStore` 对大于阈值的字符串（`kBlobStringThreshold = 1024`）以及序列化后超过 `kBlobContainerThreshold = 4096` 的容器，写入 `blobs/<xxh3_hex>`（canonical JSON），日志/快照的 wire 值只保留 `{"$blob":"<16hex>","$size":<n>}` 引用。
- 原对象若包含保留键 `$blob`/`$size` 会整体外置，避免引用结构碰撞；blob 按内容寻址自动去重，重复模型目录/文件读取/事件 payload 只存一份。
- CRC 对 wire ops（含引用）计算；读取/折叠前解析引用并校验 blob hash/size，缺失或 hash 不匹配返回 `blob_missing` / `blob_corrupt`（fail-closed）。只读打开绝不创建 blob。
- checkpoint 成功后按 snapshot 引用集合 GC 未被引用的 blob。

## 3. 提交（Commit）与 op 词汇

一个提交是 ops 列表，校验通过后原子生效。通用校验：未知 op `kind` → `unsupported_op`；未知字段忽略；枚举值非法 → `invalid_op`；所有数字必须整数。

### 3.1 `entry`

```json
{"op":"entry","kind":"user|assistant|tool_result|system|reset|compaction|context_edit|custom|usage","body":{...},"parent":"<entryId>|null"}
```

- `parent` 省略或 `null` = 当前 `head`（无 entry 时为 null）；给定则必须指向已存在 entry。写入后该 entry 成为新 `head`。
- id 派生 `e-<seq>-<i>`（i 为本 commit 内 entry op 的 0 起序号）。
- entry 不可变；`body` 形状见 `kernel.md` §2。

### 3.2 `doc` / `doc_patch`

```json
{"op":"doc","name":"meta","v":1,"value":{...}}
{"op":"doc_patch","name":"live","v":1,"patch":{"d":{"status":{"r":"idle"}}}}
```

- `doc` 为整值替换（latest-wins）；`v` 必须等于该 name 当前已知版本（内核核心文档 v1，见 kernel.md §3）；未知 v → `doc_version_unsupported`。
- 写入磁盘时，Builder 对已有文档自动把更新编码为 `doc_patch` 差分（`{"r":新值}` 替换，`{"d":{key:子差分},"x":[删除key]}` 对象字段增量，`{}` 无变化）；`fold` 按当前文档值应用差分，文档状态始终为当前值，不保留完整旧版本历史。
- 扩展私有文档 `x.<ext>.<name>` 同样适用，由扩展负责内容形状。

### 3.3 `task`

```json
{"op":"task","type":"create|start|wait|sleep|requeue|completing|done|fail|upgrade","id":"<taskId>","...":...}
```

| type | 前置状态（CAS） | 字段 | 后置状态 |
|---|---|---|---|
| `create` | —（id 必须为 `t-<seq>-<i>` 派生且未存在） | `name`,`version`,`phase`,`owner`(null 或 taskId),`checkpoint?`(JSON),`locks?`(string[]) | `pending` |
| `start` | `pending` | — | `running`（attempt 计数派生 = start 次数） |
| `wait` | `running` | `waitingOn`(非空 string[]，见 kernel.md §4.4), `checkpoint?`, `phase?` | `waiting` |
| `sleep` | `running` | `until`(int ms), `checkpoint?`, `phase?` | `sleeping` |
| `requeue` | `running` | `phase?`, `checkpoint?` | `pending` |
| `completing` | `running` | `result?`(JSON) | `completing`（有未终态所有物时） |
| `done` | `running` 或 `completing` | `result?` | `done`（`completing` 必须所有所有物终态） |
| `fail` | `pending/running/waiting/sleeping/completing` | `error`(string), `errorKind?`("aborted"|"definition_version_mismatch"|"definition_missing"|"failed") | `failed` |
| `upgrade` | `pending/waiting/sleeping` | `version`,`checkpoint?` | 同状态（版本闸门迁移用） |

校验失败（前置状态不符/未知 type/字段缺失）→ `invalid_task_op`，整条 commit 拒绝。

### 3.4 `effect`（task-scoped journal）

```json
{"op":"effect","phase":"intent","key":"t-3-0:run:0","class":"atMostOnce","kind":"process.exec","args":{...}}
{"op":"effect","phase":"result","key":"t-3-0:run:0","ok":true,"value":{...}}
{"op":"effect","phase":"result","key":"t-3-0:run:0","ok":false,"error":"timeout","uncertain":true}
```

- `class ∈ pure|idempotent|atMostOnce`；`intent` 必须在首调用前提交（仅 `atMostOnce` 强制；`pure/idempotent` 可省 intent，但实现可统一写 intent 以便审计）。
- `result` 只能对应已有 intent，或 class 为 pure/idempotent 的任意 key（同 key 重复 result 拒绝：`duplicate_effect_result`）。
- `uncertain:true` 仅由内核在恢复时推导或显式记录；见 kernel.md §5。
- effect journal 是 task 作用域的：任务进入 `done`/`failed` 后，内核在该迁移的同一折叠过程中删除所有 `<taskId>:*` effect 记录；终态任务无需重放，结果已由 transcript entry/task outcome 承载。

### 3.5 `signal`

```json
{"op":"signal","key":"approval:ab12…","name":"approval","version":1,"value":{"decision":"allow"}}
```

- `key` 最新值生效（latest-wins）；一条 commit 可含多个 signal，按序生效。同一 key 可重复写（覆盖）。
- `name`/`version` 必须匹配 registry 中声明（若提供 catalog；无 catalog 测试可放宽）。

### 3.6 `recipe`

```json
{"op":"recipe","v":1,"model":"...","provider":"...","wire":"anthropic-messages","effort":"off|low|medium|high|max",
 "sections":[{"name":"preamble","hash":"<16hex>"}],"tools":[{"name":"Read","hash":"<16hex>"}],
 "toolDeltas":[],"cacheBreakpoints":[...],"contextHead":"e-...|null",
 "registrySnapshot":[{"name":"coding","version":"0.1.0","hash":"<sha256 64hex>"}],
 "bodyHash":"<16hex>","url":"https://...","headers":[...]}
```

- `id = r-<seq>-<i>`；不可变。`bodyHash = xxh3_64(最终 HTTP 请求体 bytes)`（见 kernel.md §6 recipe 规则）。

## 4. 提交构建 API（`kernel/commit`）

```cpp
namespace thinking::kernel {
struct OpBatch { std::vector<Op> ops; };            // JSON 值形态由实现定义
class SessionWriter {                                 // 单写者；线程安全：内部串行化
  // 校验 ops、分配 seq/ts/派生 id、写日志 + fsync；返回 CommitInfo{seq, entryIds, taskIds, recipeId}
  std::expected<CommitInfo, Error> commit(std::vector<Op> ops, CommitOptions opts = {});
  // opts.close_with_wait=false；opts.sync=true（默认）
};
}
```

- 校验在写前完成（全有或全无）；校验失败不消耗 seq。
- 并发调用按到达序串行；group commit 合并 fsync（默认最多等 5ms 或队列空即刷）。
- 注入崩溃点（编译期/环境变量 `THINKING_CHAOS_KILL_AT`）见 testing.md。

## 5. Checkpoint（快照）与日志回收

`snap-<seq>.snap` 单文件 canonical JSON（checkpoint 基线，默认只保留最新一份）：

```json
{"kind":"snapshot","v":1,"format":1,"sessionId":"...","seq":7,"stateHash":"<16hex>","state":{...展开的 SessionState...}}
```

- `state` 按 blob-ref 编码（大值外置），解码后校验 `stateHash = xxh3_64(canonical(resolvedState))`；`seq` 为 checkpoint 基线提交；`state` 不包含已退休的终态 task effect。
- 写 checkpoint 时机：当前活跃日志达到 `intervalCommits`（默认 256）或 `bytesThreshold`（默认 8 MiB）时；写 `snap-<seq>.snap` 并 fsync，随后写 `base.json {"seq":<seq>}`，再删除旧 `log-*.seg`（回收所有 ≤baseSeq 的提交）并 GC 未引用 blob。崩溃安全顺序保证：base marker 前旧日志仍在；base 后旧日志被跳过/清理。
- 打开算法：`LogReader` 读取 `base.json` 的 `baseSeq`（缺省 0）；日志中 `seq ≤ baseSeq` 的行视为旧日志跳过，保留的提交必须从 `baseSeq+1` 连续。`loadState` 以日志尾（无保留日志时为 baseSeq）为 tail，选择校验通过的 `snap-*` 并从该快照折叠保留尾部提交；无有效快照则从头折叠保留日志。只读打开不清理/不写盘。

## 6. 打开模式

- `openReadOnly(sessionId)`：只读；不截断、不写 checkpoint、不清理、不创建 blob/write.lock；不执行任务、不启动运行时。
- `openWritable(sessionId)`：获取 `write.lock`（失败 `session_busy`）；处理尾部撕裂截断；加载/校验 checkpoint 与尾部日志；达到阈值时写新 checkpoint 并回收旧日志与无效 blob。
- 本项目尚未发布：**只有当前单一存储格式**，不设计旧格式解码、迁移器或兼容分支；未知/非法格式字段直接 fail-closed。
- 错误码：`not_found`、`session_busy`、`log_corrupt`、`unsupported_op`、`invalid_op`、`doc_version_unsupported`、`snapshot_mismatch`、`blob_missing`、`blob_corrupt`、`io_error`。

## 7. 状态哈希与折叠确定性

- `fold(header, records) -> SessionState` 纯函数；同样输入任何进程逐字段相同；快照 `state` 与全量折叠结果 `canonical` 字节相等（I1）。
- SessionState 规范化序列化：键序按 canonical 排序；不包含派生缓存（调度队列、wakeState、投影缓存）。
- 每个 commit 只在其全部 ops 折叠成功后可见；读侧（视图/状态查询）看到的 `seq` 永远对应完整提交。
