# 运行时规格（C++ 宿主 · QuickJS · 效应执行器 · C ABI）

实现位置：`src/runtime/{js,effect,host,clock,loop}/`、`cli/`、`include/thinking/`。对应 plan S3。

## 1. 构建目标与公开头

| 目标 | 内容 | 依赖 |
|---|---|---|
| `thinking_kernel`（`thinking::kernel`） | 日志/折叠/任务/效应/recipe/视图 | 仅 C++23 std + `xxhash` |
| `thinking_textfile`（`thinking::textfile`，已存在） | hashline/fs_ops/原子写 | `xxhash` |
| `thinking_runtime`（`thinking::runtime`） | runtime + 全部 effect providers | kernel、textfile、quickjs-ng(v0.18.0 FetchContent)、libuv、simdjson、xxhash、libcurl、sqlite3 |
| `thinking_c`（共享库 `libthinking_c.{dylib,so,dll}`） | 导出 C ABI（§3），供外部 FFI / 任意语言嵌入 | runtime（静态链入） |
| `thinking_cli` | 命令行（§8） | runtime |
| `thinking_tui`（可选，C++23 + RTXUI 单进程） | 默认真实模式连接 Host/视图协议（`--demo` 为 mock UI 快照） | `rtxui` + `thinking_runtime` |

CMake 选项：`THINKING_BUILD_RUNTIME`（runtime/Host/C ABI；OFF 时仅内核，不 require QuickJS/CURL/SQLite3/Bun）、`THINKING_BUILD_C_API`、`THINKING_BUILD_TESTS`、`THINKING_BUILD_CLI`、`THINKING_BUILD_EXTENSIONS`（TS 内建扩展构建，默认顶层 ON；消费方默认 OFF 不要求 Bun）、`THINKING_BUILD_TUI`（默认顶层 ON）、`THINKING_INSTALL`（顶层 ON，消费方 OFF）、`THINKING_QUICKJS_BOOTSTRAP`（顶层 ON，消费方 OFF）、`THINKING_QUICKJS_TARGET`（宿主提供）、`THINKING_EXTENSIONS_PREBUILT_DIR`（预构建扩展目录）、sanitizer 变量 `THINKING_SANITIZERS=OFF|asan|ubsan|tsan`。runtime 要求宿主提供 QuickJS-ng v0.18.0 target `QuickJS::qjs`（或 `qjs`；顶层独立构建由 bootstrap 固定 URL+SHA256 自举）；prelude 编译期嵌入二进制。顶层 `CMAKE_EXPORT_COMPILE_COMMANDS ON`、`thinking_enable_strict_warnings` 施加到所有自有目标；第三方头一律 `SYSTEM`。

公开头（`include/thinking/`）：

- `version.h`：`THINKING_VERSION_{MAJOR,MINOR,PATCH}`、`THINKING_C_ABI_VERSION 1`、`THINKING_LOG_FORMAT_VERSION 1`。
- `session.h`：C++ 会话门面：`createSession / openSession / openReadOnly / listSessions / forkSession / exportSession`。
- `view.h`：`ViewHandle`（`openView/loadEarlier/fillGap/resume/close`）。
- `host.h`：`Host`：`Host::create(HostOptions)`、`poll(max, wait)`、`submit(CommandEnvelope)`、`wakeState(session)`、`shutdown()`；`HostOptions{sessionsRoot, extensionsDir?, builtinsBundlePath?, clock?: std::function<int64_t()>, maxParallel=8, runtimeThreads=1}`。
- `c_api.h`：纯 C ABI（§3）。

所有 `std::expected<T, Error>` 错误面；`Error{code, message}`。

## 2. Host 线程模型

- **Host 不自占进程主线程**：Host 内部创建一个运行时线程（`runtime-loop`，运行 libuv `uv_loop_t` 与调度泵）和一个（可选）worker 线程池（QuickJS step 执行；默认并入 runtime-loop 也可，受 `runtimeThreads` 控制）。C 调用（线程安全，内部 mutex 串行）把命令投进输入队列并唤醒 loop；`poll()` 从输出队列取事件（阻塞至多 `timeout_ms`，无事件返回空数组）。
- **绝不从非调用线程回调外部代码**：事件只进输出队列，由调用方 `poll()` 拉取。
- 调度循环（runtime-loop）：`advanceClock(now)` → kernel `Scheduler::pump` → 若产生 StepRequest：租一个 QuickJS 上下文并异步执行 step（Promise 完成回调回 runtime-loop）→ step 内的 effect 请求经 kernel journal 流程 → effect provider 完成 → kernel commit → 推送事件到输出队列。
- 定时：runtime 线程按提交/事件唤醒并调度到最近的 `sleeping.until`；空闲时仅保留 50ms 低频兜底扫描（通过会话文件指纹检测外部写入，未变化时命中缓存，不重复解码日志/快照）；`SHUTDOWN` 停止泵、取消在跑 step（2s 宽限），不写 fail。
- 无 socket/HTTP/WS：进程内调用或 stdio JSON 行（CLI `host` 子命令）两种传输，消息同形（§4）。

## 3. C ABI（`include/thinking/c_api.h`）

```c
#define THINKING_C_ABI_VERSION 1
typedef struct thinking_host thinking_host;
const char* thinking_version(void);                 // "MAJOR.MINOR.PATCH"
void thinking_free(char* s);                         // 释放所有由本库返回的字符串

// options_json: {"sessionsRoot":"...","extensionsDir":"...","builtinsBundlePath":"...","maxParallel":8}
// 返回 0 成功；非 0 失败并把错误 JSON 写入 *err_json（调用方 thinking_free）。
int thinking_host_new(const char* options_json, thinking_host** out, char** err_json);
void thinking_host_free(thinking_host* host);

// 提交一个命令 JSON（§4.1），同步返回响应 JSON（{"id":..,"ok":true,"result":..} 或 {"id":..,"ok":false,"error":{"code","message"}}）。
// 内部可能写盘（fsync）；不得在实时线程外并发调用（实现内部串行）。
int thinking_host_submit(thinking_host* host, const char* command_json, char** out_json, char** err_json);

// 取事件：返回 JSON 数组文本（可能为 "[]"）；timeout_ms 最大阻塞；max_events 上限。
int thinking_host_poll(thinking_host* host, int max_events, int timeout_ms, char** out_json, char** err_json);

// 便捷：查询会话 wakeState 与摘要。
int thinking_host_query(thinking_host* host, const char* query_json, char** out_json, char** err_json);
```

- 线程：调用方任意线程串行调用；库内部自己加锁。所有返回 char* 由 `thinking_free` 释放。
- C++ TUI（`src/demo/`，ADR 0024）直接链接 `thinking_runtime`：UI 线程以 `PostDelayedTask` 轮询 `Host::poll` 并归约事件（只有 UI 线程改组件），慢 `invoke`（目录/登录设备流）在后台 FIFO 工作线程 `Host::submit`，取消在飞 invoke 时用控制线程提交 `abort` 置 abort-cancel 标志；C ABI 仍保留供外部 FFI 使用（`THINKING_LIB`/`dlopen` 不再属于 TUI 启动参数）。

## 4. 宿主 JSON 消息

### 4.1 命令（`thinking_host_submit`）

统一信封：`{"id":<u32>,"cmd":"<name>", ...args}` → 响应 `{"id":..,"ok":true,"result":{...}}` 或 `{"id":..,"ok":false,"error":{"code","message"}}`。

**活动会话的延迟命令**：该会话正在执行长活 step 时，写命令（`sendInput`/`approval`/`abort`/`compact`/`setModel`/`setEffort`/`setAccess`/`rename`/`archive`/`invoke`）登记到 `pendingCommands` 并立即返回带 `"deferred":true` 的回执（`sendInput` = `{queued:true, deferred:true}`；`compact` = `{queued:true, deferred:true}`；其余按原形状加 `deferred:true`），**不返回伪造的 `inboxId`/`taskId`**——这些 ID 只在实际落盘后通过 `view.commit`/`task.changed` 可见；延迟命令真正 dispatch 失败时推 `{type:"error", session, code, message, command, commandId}` 事件，以 `commandId` 对应 submit 信封的 `id`。

| cmd | args | result |
|---|---|---|
| `createSession` | `{cwd, title?, model?, provider?, writableRoots?, accessMode?:"full", approvalMode?:"auto", extensions?}` | `{sessionId}` |
| `openView` / `loadEarlier` / `fillGap` / `resume` / `closeView` | 见 kernel.md §7（经 submit 或 query 均可；view 事件经 poll） | 同 kernel.md §7 |
| `sendInput` | `{session, text, mode:"prompt"\|"steer"\|"follow_up", quotes?:[Json]}` | `{queued:true, inboxId}` |
| `abort` | `{session}` | `{aborted:true}` |
| `approval` | `{session, key, decision:"allow"\|"deny"}` | `{ok:true}` |
| `setModel` / `setEffort` | `{session, model?, provider?, effort?}` | `{ok:true}` |
| `setAccess` | `{session, accessMode?, approvalMode?, writableRoots?}` | `{ok:true}` |
| `compact` | `{session, instructions?}` | `{taskId}`（创建 `compact@1` 任务） |
| `invoke` | `{session, command:"login_select"\|"login"\|"login_api_key"\|"login_cancel"\|…, args:{...}}` | `{ok:true, result?}`（分派给扩展 command handler；未知命令 `unknown_command`；handler 同步执行，slow handler 的 `ctx.emit` 会在提交前即时进入事件队列） |
| `fork` | `{session, atEntryId?}` | `{sessionId}` |
| `export` | `{session, format:"markdown"\|"jsonl"}` | `{content}` |
| `rename` | `{session, title}` | `{ok:true}` |
| `listSessions` | `{root?}` | `{sessions:[{sessionId,title,cwd,model,updatedAt,archived?}]}`（`updatedAt` = 创建时间与最后 commit ts 的较大值，供最近活跃排序） |
| `applyRegistry` | `{extensionsDir?, builtinsBundlePath?}` | `{registryHash}` |
| `wakeState` | `{session}` | `{active,at}` |
| `shutdown` | `{}` | `{ok:true}` |

**invoke 即时事件**：`invoke` 的 JS step 内 `ctx.emit(type,payload)` 除写入 draftOps（提交为 `custom` entry）外，还通过 `JsStepCallbacks::onEvent` 立即向 Host 事件队列推一条 `{type:"event", session, name:type, payload}`；step 完成后提交 draftOps 时推进 `eventScanSeq`，避免提交扫描重复发射。普通任务 step 的 `ctx.emit` 仍在提交后经 `emitAfterCommit` 发出。`Host::submit` 是线程安全的，但同步持有命令串行锁：客户端可把可能阻塞的 `invoke` 放在工作线程，并可并发 `submit({cmd:"abort", session})`（abort 在等待锁前先置 abort-cancel 标志，使在跑 JS step 在定时器/网络等待中快速退出）。

### 4.2 事件（`thinking_host_poll` 返回数组元素）

所有事件含 `"type"` 与 `"session"`（除全局 `wake` 可仅 session）：

- `view.commit`（kernel.md §7）
- `live.patch` / `live.close`（kernel.md §7；D10）
- `wake`：`{type:"wake", session, active, at}`
- `task.changed`：`{type:"task.changed", session, task:TaskRecord}`（可选调试/检查面板）
- `event`：扩展 `ctx.emit(type, payload)` 的透传（已作为 custom entry 提交）：`{type:"event", session, name:<type>, payload}`；普通 step 提交后发出，`invoke` 的 handler 执行期间即时发出（提交后不重复，见 §4.1 末注）
- `error`：`{type:"error", session?, code, message}`（延迟命令 dispatch 失败时附 `command` 与 `commandId`）

### 4.3 只读会话

`createSession` 的 `openReadOnly` 等价通过 `openView`（会话路径只读打开）；`poll` 不产生该会话的执行事件；`sendInput` 等写命令返回 `read_only`。

## 5. QuickJS 运行时（`src/runtime/js/`）

- **池**：`JsPool` 管理若干 QuickJS `JSRuntime/JSContext`（懒创建、用完归还；每 step 独立 context，无跨 step 全局状态）。limits：内存 256 MiB、栈 1 MiB、step 墙钟超时默认 120 s（`HostOptions.stepTimeoutMs`；codemode 单独上限见 extensions.md）；InterruptHandler 到点中断；`JS_FreeRuntime` 后断言 `gc_obj_list` 为空（无泄漏）。
- **class id**：所有 QuickJS class id 在**每个 runtime** 上用 `JS_NewClassID` 注册（不得用全局 static id），避免多 runtime/多线程冲突。
- **bundle 加载**：注册表（`Registry`）由 `extensions/dist/manifest.json` + 内建 bundle 构成；每 bundle 记录 `{name, version, sha256(64hex), path}`；QuickJS 通过内置模块加载器加载 bundle（ESM→esbuild 产物为单文件 IIFE/ESM；实现约定：bundle 必须导出一个默认对象 `ExtensionDefinition`，由 runtime 注入 `globalThis.__thinkingDefineExtension(def)` 调用或采用 `export default`）。加载后按 `tasks/tools/commands/sections/signals` 建立分发表。
- **step 调用**：`StepRequest` → 查找提供该 task 定义的扩展 bundle → 新 context → 注入 `engine:*` 模块与 `ctx` → 调用 `tasks[name@version].phases[phase](ctx, checkpoint)`（可 async）→ await Promise（libuv 驱动）→ 校验返回的 Outcome JSON → 回调 kernel。
- **确定性环境**（prelude 注入，覆盖全局）：
  - `Date.now()` / `new Date()` 无参 → `ctx.now()`（虚拟时钟，见下）；`Math.random()` → 种子 PRNG（xorshift128+，种子 = 前 8 字节 `sha256(taskId + ":" + phase)`；重入同 taskId/phase 同序列）。
  - 无 `fetch`、`process`、`require`、`fs`、`Buffer`；仅 `globalThis` 上暴露：`console`（→ `ctx.log`）、标准 JS 内建、`engine:*` 模块、step 参数。
  - 虚拟时钟：初值 = 本次 `start` commit 的 `ts`；`ctx.sleep(ms)`/`engine:runtime.sleep(ms)` 真实定时 `ms`（等待事件循环驱动，可被 abort/step timeout 中断）后把虚拟时钟 `+= ms`；`setTimeout(fn,ms,...args)` 真实定时并在触发时把虚拟时钟推进到 `max(now, scheduledAt+ms)`；`clearTimeout(id)` 真正取消并返回 boolean。所有 `ctx.effect` 的结果均 journal 化，重放不依赖墙钟。
  - 重复 `Math.random`/日期读取不产生副作用；测试用假时钟可把 `sleep` 改为立即推进（测试模式 `THINKING_VIRTUAL_TIME=1`）。
- **ctx API**（TS 声明同时放在 `extensions/thinking.d.ts` 供扩展类型检查）：`ctx.readTextFile(path)` / `ctx.listDir(path)` 也经同 ordinal 的 journaled `fs.read`/`fs.listDir`（pure）执行，不做绕过 journal 的同步文件 IO：崩溃重放使用记录结果，磁盘后续变化不会改变同一 step 的输入字节。

```ts
interface StepCtx {
  readonly taskId: string; readonly sessionId: string; readonly phase: string;
  now(): number; random(): number; sleep(ms: number): Promise<void>;
  nextEffectOrdinal(phase?: string): number;            // 指定 phase（省略=当前）下一个未使用的 effect ordinal；用于 yield checkpoint.effectBase 精确步进
  signal: AbortSignal;                                  // abort/超时触发
  checkpoint: unknown;                                  // 本次 entry 的 checkpoint（只读；更新走 Outcome）
  effect(kind: string, args: unknown, opts?: { class?: "pure"|"idempotent"|"atMostOnce"; onUncertain?: "ask"|"retry"|"skip" }): Promise<EffectResult>;
  appendEntry(kind: string, body: unknown, parent?: string | null): void;   // 进 draftOps
  setDoc(name: string, v: number, value: unknown): void;                    // 进 draftOps
  emitSignal(key: string, name: string, version: number, value: unknown): void;
  emit(type: string, payload?: unknown): void;          // 写 custom entry {customType:"event:"+type} 进 draftOps + 事件透传
  log(level: string, msg: string): void;
}
type EffectResult = { ok: true; value: unknown } | { ok: false; error: string; uncertain?: true; skipped?: true };
```

### 5.1 `engine:*` 模块（对已移植 opencode 代码兼容）

| 模块 | 接口 | 落到 effect kind |
|---|---|---|
| `engine:runtime` | `now() sleep(ms) setTimeout(fn,ms) clearTimeout(h) createAbortController() emit(type,payload) log(level,msg) print(x)` | 虚拟时钟/本地；`emit` → `ctx.emit` |
| `engine:net` | `fetch(req:{url,method?,headers?:string[],body?,signal?}): Promise<{status,headers:Record<string,string>,body:string}>` | `net.fetch`（GET/HEAD `idempotent`；其它 `atMostOnce`）；HTTP 状态不抛错，传输错误 reject |
| `engine:crypto` | `sha256(data): string`、`randomBytes(n): Uint8Array` | `crypto.sha256`（pure）、`crypto.randomBytes`（pure，结果 journal 化） |
| `engine:granted` | `read(path): string`、`write(path,content): void`、`readStore(name,key): string`、`writeStore(name,key,value): void` | `granted.read`（pure）、`granted.write`（idempotent）、`granted.readStore`（pure）、`granted.writeStore`（idempotent） |
| `engine:fs` | `read_file(path,offset?,limit?)`、`readBytes(path)`、`write_file(path,content)`、`file_info(path)`、`list_dir(path)`、`create_dir(path)`、`remove(path)`、`absolute_path(path)` | 映射到 `fs.*` effect（见 §6 表） |

- 所有 `engine:*` 函数必须是异步或同步语义依原 TS 代码；callback 走当前 step 的 ctx（通过 JS 上下文绑定，不靠全局）。
- `engine:runtime.AbortSignal` 形状：`{aborted:boolean, throwIfAborted():void, addEventListener("abort",fn)}`；`createAbortController()` 返回 `{signal, abort()}`；`ctx.signal` 的 abort 在 kernel abort/超时/关停时触发，并作为 `engine:net` abort 的联动源。
- 移植的 `extensions/providers/opencode/*` 必须能在该模块面上原样运行（Bun 垫片 `tests/support/engine/*` 是参考实现语义）。

### 5.2 注册表与热更新

- `Registry` 内存结构：`extensions: Map<name, {version, sha256, bundlePath, def}>`；`applyRegistry` 命令重建（按 `extensions/dist/manifest.json` + 内建目录；新 bundle 的 sha256 已变则重载）；随后新启动的任务/请求使用新注册表；运行中任务按 `name@version` 固定，版本不匹配按 kernel §4.2 闸门。
- 会话 `agent.extensions` 记录生效扩展 `[{name,version}]`；缺扩展时 recipe 的 `registrySnapshot` 标 `missing`，generation 在 `prompt` 文档记录并以错误中止（`extension_missing`）。

## 6. Effect kinds 与 providers（`src/runtime/effect/`）

统一 provider 接口（C++）：`EffectProvider::perform(kind, args, EffectContext{signal, sessionId, taskId, writableRoots, config}) -> Result`。内核/host 只通过 journal 流程调用它。

| kind | 默认 class | args | result | 实现要点 |
|---|---|---|---|---|
| `fs.read` | pure | `{path, offset?, limit?, withTag?}` | `{content}`；`withTag:true` 时附 `{tag 全文 tag, totalLines}`（journal 只落分片+元数据） | textfile `thinking::fs::ReadFile`/`ReadFileTagged` |
| `fs.readBytes` | pure | `{path, maxBytes?}` | `{dataBase64, mimeType?}` | `thinking::fs::ReadBytes`（默认 16MiB cap） |
| `fs.write` | idempotent | `{path, content}` | `{bytes}` | 覆盖写 + 自动建父目录；围栏检查 |
| `fs.edit` | atMostOnce | `{patch, writableRoots?}` | `PatchResult` JSON（`thinking::edit::EditPatch`） | hashline 套件；快照出处走 `textfile` 文档（extensions.md §4） |
| `fs.listDir` / `fs.fileInfo` / `fs.exists` | pure | `{path}` | 旧 fs_ops 对应结构 | |
| `fs.createDir` | idempotent | `{path}` | `{created}` | |
| `fs.remove` | atMostOnce | `{path}` | `{}` | 缺路径 no-op |
| `fs.absolutePath` | pure | `{path}` | `{abs}` | 展开 `~`、相对当前 cwd（会话 meta.cwd） |
| `process.exec` | atMostOnce | `{command, cwd?, timeoutMs?, env?}` | `{stdout, stderr, exitCode, timedOut?, killed?}` | `/bin/sh -c`（Windows `cmd /c` 或 PowerShell 规则同旧）进程组；超时/取消 SIGKILL 进程组（Windows `taskkill /F /T`）；输出流式转 live（`tools.<callId>.output`）；阈值截断（2000 行/128KiB，保留头尾） |
| `net.fetch` | GET/HEAD idempotent，其它 atMostOnce | `{url, method?, headers?, body?, timeoutMs?}` | `{status, headers, body}` | libcurl multi；跟随最多 5 次重定向（http→https 允许，https→http 拒绝）；总超时默认 60s；响应体上限 16 MiB；取消 → AbortError |
| `llm.stream` | idempotent | `{wire, url, headers, body, model, provider?, signal?}` | `{ok:true, stopReason, blocks:[Block], usage:{input,output,cacheRead,cacheWrite,costMicros?}, providerState?}` 或 `{ok:false, error, errorClass, status?, errorBody?}` | **禁重定向**；连接复用（curl multi，同 host 复用）；暂停式背压（消费方暂停时暂停读）；确定性取消；SSE 解析健壮性（Flush 一致性/安全取值/refusal/content_filter/reasoning_tokens）；流式事件经 live 补丁外发；错误分类见 extensions.md §7；`body` 字节由扩展按 recipe 渲染提供（内核记录 `bodyHash` 校验） |
| `crypto.sha256` | pure | `{data}`（string 或 base64 bytes? 约定 `{text}` 字符串） | `{hex}` | CommonCrypto(macOS)/OpenSSL EVP(Linux)/CNG(Windows) |
| `crypto.randomBytes` | pure（journal 化） | `{n}` | `{base64}` | 系统 CSPRNG |
| `granted.read` / `granted.write` | pure / idempotent | `{path}` / `{path, content}` | `{content}` / `{}` | 授予文件面：仅允许会话配置的 granted 文件路径（见 host 注入）；写 0600 原子 |
| `granted.readStore` / `granted.writeStore` | pure / idempotent | `{name, key}` / `{name, key, value}` | `{value}`（无行 `""`） / `{}` | SQLite 凭证库（GrantedStore）：表结构同 opencode v2 `credential`；`writeStore` 同集成已有行 UPDATE value/time_updated，否则 INSERT active=1 且旧行去活；db 路径从 HostOptions.grantedStores 映射 `name→path`；未授予 fail-closed |
| `mcp.call` | 默认 atMostOnce | `{server, tool, args}` | MCP tool result JSON | MCP 客户端（stdio/HTTP）见 extensions.md §12 |

- 读写围栏（ExecutionWorld）：`accessMode=="sandbox"` 时所有落盘目标（`fs.write/edit/remove/createDir`、`process.exec` 若声明写路径、codemode 嵌套）必须落在 `meta.writableRoots` 内（按解析后的真实路径 canonicalize 后前缀判定）；越界返回 `fence_denied` 且不落盘；读不设围栏（与旧 thinking 一致）。full 模式无围栏。
- `grantedStores`/`grantedFiles` 由 `HostOptions` 注入（CLI flags/env：`THINKING_GRANTED_STORE=name=path`；TUI 适配器从 env/`~/.pi` 取模型凭据注入）。

## 7. 崩溃/恢复

- Host 启动/打开会话：kernel 读日志折叠；正确处理尾部撕裂；running 任务按 kernel §4.3 恢复重入；atMostOnce 未决 effect 进入 uncertain 路径；快照校验失败回退全量折叠。
- 混沌钩子（测试）：环境变量 `THINKING_CHAOS_KILL_AT=<point>`，points：`before_commit`、`after_write_before_fsync`、`after_commit`、`mid_effect_after_intent`、`mid_step`。触发即 `_exit(137)`（模拟 kill -9）。

## 8. CLI（`thinking_cli`）

```
thinking_cli new [--cwd DIR] [--model M] [--provider P] [--title T]      # 输出 sessionId
thinking_cli prompt <sessionId> <text> [--mode prompt|steer|follow_up]  # 投递输入并等待 run 结束（可 --wait 0 不等待）
thinking_cli show <sessionId> [--json]                                  # 折叠摘要（seq/docs/tasks/entries 数量）
thinking_cli fold <sessionId>                                           # 打印 canonical state JSON（调试）
thinking_cli watch <sessionId>                                          # 持续打印 poll 事件 JSON 行
thinking_cli export <sessionId> [--format markdown|jsonl]
thinking_cli list
thinking_cli view <sessionId> [--cursor N] [--max N]
thinking_cli host                                                       # stdio JSON 行桥：stdin 命令 JSON 行 → stdout 响应/事件 JSON 行（调试/非 FFI 客户端）
thinking_cli version
```

- 退出码：0 成功、1 业务错误、2 用法/IO 错误。`prompt` 等待条件：会话 `wakeState.active == false` 且本输入被应答（submission done/unanswered）。
- CLI 与 C ABI 共用 Host 实现（同一线程模型）。
