# 日志与存储规范（单格式）

实现位置：`src/kernel/log/`、`src/kernel/state/`、`src/kernel/commit/`。对应 plan S1。

## 1. 磁盘布局

会话根目录由宿主配置（CLI 默认 `~/.local/share/thinking/sessions/`，macOS 可 `~/Library/Application Support/Thinking/sessions/`）；每会话一个目录，按记录类别物理分文件：

```
<sessionsRoot>/<sessionId>/
  header.json                # {"format":1,"sessionId":"<uuidv7>","createdAt":<ms>}
  write.lock                 # 仅可写打开期间 flock(LOCK_EX)；只读打开不碰
  commits-000001.log         # 提交 marker 文件（段文件；行式 UTF-8 JSON，见 §2）
  entries.log                # entry 记录（唯一转录存储；仅追加，checkpoint 不重写）
  tasks.log                  # checkpoint 之后新增 task 记录（checkpoint 后回收）
  misc.log                   # signal/recipe/其它 op 记录（checkpoint 后回收）
  docs/<name>.log            # 文档 doc/doc_patch 记录（checkpoint 后回收；当前值在快照中）
  journals/<taskId>.jsonl    # task-scoped effect 记录（终态任务退休；checkpoint 后旧 tail 可回收）
  blobs/<hash>               # 内容寻址大值 blob（见 §2.1）
  base.json                  # checkpoint 基线标记 {"seq":<seq>}（见 §5）
  snap-<seq>.snap            # checkpoint/快照（单份，见 §5）
```

- `header.json` 用 `writeAtomic`（同目录临时文件 + fsync + rename）写入；`format` 是日志记录编码版本（当前 1）。
- marker 段文件编号 6 位零填充，从 1 递增；默认单段上限 64 MiB（`log.segmentBytes` 可配），超过后新开下一段。只读打开按编号顺序扫所有段。
- 记录文件按 op 类别拆分：`entry` → `entries.log`；`task` → `tasks.log`；`doc`/`doc_patch` → `docs/<name>.log`；`effect` → 按 key 前缀 `<taskId>:` 写入 `journals/<taskId>.jsonl`；其余 op → `misc.log`。
- 文档均为当前值语义；文档写入编码由文档定义（`DocCatalog`）声明（见 §3.2），不保留需要 as-of 读取方的 rewindable 历史文件。
- 会话目录只在 `createSession` 时创建；其他路径**不得创建占位会话**。只读打开绝不创建/改写任何文件（含记录文件修复）。

## 2. 记录帧（marker 与分类记录）

提交由「分类记录行」+「marker 行」组成，先写记录后写 marker；marker 行落盘（fsync）才是提交点：

```json
{"seq":7,"i":0,"op":{"op":"entry","kind":"user","body":{...}}}
```

- 分类记录：一行 canonical JSON + `\n`，`seq`/`i` 为该提交内 op 序号；`op` 为 wire 形态（已做 blob 引用与 doc diff 编码）。
- marker 行（按段写入 `commits-NNNNNN.log`）：

```json
{"kind":"marker","seq":7,"ts":1766400000000,"crc":"<16hex>","ops":[{"k":"e","i":0}]}
```

- `seq` 从 1 起严格 +1；`ts` 毫秒整数；`desc.k` 为记录类别（`e` entry / `t` task / `d` doc / `f` effect / `m` 其它），`desc.i` 为该提交内 op 序号；`crc = xxh3_64(canonical({"seq":<seq>,"ts":<ts>,"ops":<wire ops>}))`，其中 wire ops 按 descriptor 顺序从分类记录取出。
- 写：group commit 批内先聚合写入所有受影响分类记录文件（每文件一次 `write`），`fsync=true` 时每个受影响记录文件 flush 一次，再写所有 marker 行（整行写满）并 flush marker 段；`fsync=false` 关闭全部 fsync（普通进程崩溃一致性）。marker 落盘是提交点，顺序保证 marker 不先于其记录持久化。单写者由 `write.lock` 保证。
- 读：按段扫 marker，逐行校验 JSON、字段、`crc` 与 `seq` 连续；按 `(k,seq,i)` 从分类文件取记录并解析 blob 引用。
  - **尾部撕裂**（最后一条记录/marker 无换行或 JSON 不完整）：只读打开视作日志终点（不修盘）；可写打开修复尾部残行、截断 marker 文件到最后一个有效提交末尾，并清理 `seq > lastValidSeq` 的未提交分类记录后再追加。
  - **中间损坏**（无效行/CRC 不符之后还有非空数据）：可写打开失败 `log_corrupt{seq?}`；只读打开在首个无效行停止（不猜测后续）。
  - 空行非法；非 marker 行非法；快照/任务当前值/文档当前值在单独文件。

### 2.1 大值 blob 与日志/快照编码

- `BlobStore` 对大于阈值的字符串（`kBlobStringThreshold = 1024`）以及序列化后超过 `kBlobContainerThreshold = 4096` 的容器，写入 `blobs/<xxh3_hex>`（canonical JSON），日志/快照的 wire 值只保留 `{"$blob":"<16hex>","$size":<n>}` 引用。
- 原对象若包含保留键 `$blob`/`$size` 会整体外置，避免引用结构碰撞；blob 按内容寻址自动去重，重复模型目录/文件读取/事件 payload 只存一份。
- CRC 对 wire ops（含引用）计算；读取/折叠前解析引用并校验 blob hash/size，缺失或 hash 不匹配返回 `blob_missing` / `blob_corrupt`（fail-closed）。只读打开绝不创建 blob。
- checkpoint 成功后按保留 snapshot 与记录文件引用集合 GC 未被引用的 blob。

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
- 写入磁盘时，`CommitBuilder` 只按文档定义声明的编码执行：`Delta` 文档对已有文档把更新编码为 `doc_patch` 差分（`{"r":新值}` 替换，`{"d":{key:子差分},"x":[删除key]}` 对象字段增量，`{}` 无变化且对任意 JSON 形状都是 no-op）；`Full` 文档始终写整值 `doc`。核心文档编码在 `kernel/state/doc.h` 定义表中逐一声明（数组形状的 `inbox` 为 `Full`，其余核心对象文档为 `Delta`），扩展通过 `ExtensionDefinition.documents` 声明私有文档编码。
- 扩展私有文档 `x.<ext>.<name>` 同样适用，由扩展负责内容形状。
- `fold` 对所有文档均为纯函数应用（`doc` 整值替换、`doc_patch` 增量应用），不改变状态语义；所有文档只保留当前值，checkpoint 后 tail 记录回收。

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
{"kind":"snapshot","v":1,"format":1,"sessionId":"...","seq":7,"stateHash":"<16hex>","entriesHash":"<16hex>","state":{"seq":7,"docs":{...},"tasks":{...},"effects":{...},"signals":{...},"recipes":{...},"counters":{...}}}
```

- `state` 只含可变状态（`docs`/`tasks`/`effects`/`signals`/`recipes`/`counters`），不内联 entries；按 blob-ref 编码（大值外置），解码后校验 `stateHash = xxh3_64(canonical(resolvedState))`；`entriesHash = xxh3_64(canonical(entries/entryOrder/head))` 用于校验从 `entries.log` 重建的 entries；`seq` 为 checkpoint 基线提交。
- 写 checkpoint 时机：当前活跃日志达到 `intervalCommits`（默认 256）或 `bytesThreshold`（默认 8 MiB）时；写 `snap-<seq>.snap` 并 fsync，随后写 `base.json {"seq":<seq>}`，再删除旧 `commits-*.log`（回收所有 ≤baseSeq 的提交）、清空 tail `tasks.log`/`misc.log`/`docs/`/`journals/`（`entries.log` 保持仅追加不重写），最后按保留 snapshot 与记录文件的引用集合 GC 未引用 blob。崩溃安全顺序保证：base marker 前旧日志仍在；base 后旧日志被跳过/清理。
- 打开算法：`LogReader` 读取 `base.json` 的 `baseSeq`（缺省 0）；日志中 `seq ≤ baseSeq` 的行视为旧日志跳过，保留的提交必须从 `baseSeq+1` 连续。`loadState` 以日志尾（无保留日志时为 baseSeq）为 tail，按 seq 降序选择 `stateHash` 有效且从 `entries.log` 重建 entries 的 `entriesHash` 相符的 `snap-*`，附加 entries 后折叠保留尾部提交；无有效快照时仅在 `baseSeq == 0` 从头折叠保留日志，`baseSeq > 0` 缺失有效快照 fail-closed（`log_corrupt`）。只读打开不清理/不写盘。

## 6. 打开模式

- `openReadOnly(sessionId)`：只读；不截断、不写 checkpoint、不清理、不创建 blob/write.lock；不执行任务、不启动运行时。快照全部无效且 `baseSeq > 0` 时默认返回 `log_corrupt`；仅调用方显式传 `allowDegraded=true`（host `export` 命令）才退化为**只读降级打开**：只要 `entries.log` 存在，仅从它重建 transcript（`Session::degraded() == true`，`state.seq = 日志尾 seq`，可变状态为空），不可写、不执行任务；父链投影/fork/子代理通知等默认调用方不会拿到降级状态，缓存不把该状态用于默认或可写打开。`entries.log` 缺失时仍返回 `log_corrupt`。
- `openWritable(sessionId)`：获取 `write.lock`（失败 `session_busy`）；处理尾部撕裂截断；加载/校验 checkpoint 与尾部日志（快照全部无效且 `baseSeq > 0` 即 `log_corrupt`，不做降级）；达到阈值时写新 checkpoint 并回收旧日志与无效 blob。
- 本项目尚未发布：**只有当前单一存储格式**，不设计旧格式解码、迁移器或兼容分支；未知/非法格式字段直接 fail-closed。
- 错误码：`not_found`、`session_busy`、`log_corrupt`、`unsupported_op`、`invalid_op`、`doc_version_unsupported`、`snapshot_mismatch`、`blob_missing`、`blob_corrupt`、`io_error`。

## 7. 状态哈希与折叠确定性

- `fold(header, records) -> SessionState` 纯函数；同样输入任何进程逐字段相同；快照可变状态与折叠结果的可变部分 canonical 一致，entries 由 `entries.log` 唯一承载（I1）。
- SessionState 规范化序列化：键序按 canonical 排序；不包含派生缓存（调度队列、wakeState、投影缓存）。
- 每个 commit 只在其全部 ops 折叠成功后可见；读侧（视图/状态查询）看到的 `seq` 永远对应完整提交。
