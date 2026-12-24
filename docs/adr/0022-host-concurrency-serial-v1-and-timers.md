# ADR 0022：Host 提交并发、长活 step 出锁与 v1 串行调度

- 状态：接受（评审反馈处理）
- 背景：`Host::submit` 原在持 `commandMutex` 期间同步 dispatch，而 `runtimeLoop` 整轮 pump（含同步执行的 `llm.stream`/`process.exec`/`codemode` 与定时等待）持同一把锁；流式请求期间 `sendInput(steer/follow_up)`、`approval`、`compact`、`abort` 等 submit 全被阻塞，TUI 经 `bun:ffi` 同步调用时主线程一起卡住。同时 `jsSleep`/`setTimeout` 原为同步立即 resolve/no-op，重试无退避、device-flow 轮询空转。
- 决策：
  1. `commandMutex` 只作短临界区锁：runtime 线程在跑整段 JS step 及长活 effect provider 时释放；effect journal 查找/写 intent/写 result 的短提交重新加锁，长 `performHostEffect` 期间不持锁。
  2. 活动会话（`activeStepSession`）的写命令在 step 期间由 `submit` 快速登记到 `pendingCommands` 并立即返回 `deferred:true` 回执（`sendInput` → `{queued:true,deferred:true}`、`approval` → `{ok:true,deferred:true}`、`abort` → `{aborted:true,deferred:true}`、`compact` → `{queued:true,deferred:true}` 等；见 ADR 0023，不产出伪造 ID），不触碰仍被 runtime 独占的 Session 写锁；`abort` 预先置 `abortCancelRequested` 并传给 llm/process/net/定时器等协作取消；runtime 在 Session 关闭后的安全点按序 dispatch 队列并清取消标志，dispatch 失败转 `error` 事件（带 `commandId`）。会话文件 `openWritable` 的 `flock` 独占语义与日志格式不变。
  3. v1 的 runtime 线程按序同步执行同一轮 `Scheduler::pump` 产出的就绪 StepRequest（`HostOptions.runtimeThreads=1` 默认；`maxParallel` 保留为 scheduler 就绪上限/未来 worker 池参数），在代码注释与本 ADR 明示，不宣称并行执行。
  4. 真实定时器由 evaluateScript 的事件循环驱动：`ctx.sleep(ms)` 定时 `ms` 后 resolve（成功触发后虚拟时钟 `+= ms`）；`setTimeout(fn, ms, ...args)` 定时到点触发并把虚拟时钟推进到 `max(now, scheduledAt+ms)`；`clearTimeout` 真正取消并返回是否命中；等待过程每 5ms/随事件轮询检查取消与 step deadline。仅 `THINKING_VIRTUAL_TIME=1` 测试模式直通快进（sleep 立即推进、定时器按虚拟到期顺序触发）；新增 timer 时序单测与流式期间 submit 并发测试。
- 影响：`Host::submit` 在长活流式/工具/定时等待期间对 steer/abort 等快速返回；不改变日志/状态 schema；无隐藏跨 step 状态。
