# ADR 0017：Host 运行时线程栈、sanitizer JS 栈预算与等待超时缩放

- 状态：接受（T4.15 sanitizer 回归发现并修复）
- 背景：S4 完成后在 ASan/UBSan/TSan 构建下跑全量 ctest 暴露三类测试/运行环境问题：
  1. Host 的 runtimeLoop 使用 `std::thread` 默认栈（macOS 非主线程约 512KiB），而 QuickJS 通过 `JS_SetMaxStackSize` 约定可用的逻辑栈为 1MiB（runtime.md §5）。扩展 async 调用链经 QuickJS 解释器递归恢复时，正常构建能过但 ASan 插桩放大原生栈帧后会在触达 QuickJS 检查前撞原生保护页（stack-overflow 崩溃）。
  2. 把 Host 线程栈提高到 8MiB 后，QuickJS 的 1MiB 原生栈检查在 sanitizer 放大的帧下会误报 `Maximum call stack size exceeded`（generation/coding 等深层 async await 链）。
  3. TSan 下断言/请求执行慢数倍，若干既有 runtime 测试的固定 4–10s 轮询上限超时；个别工具测试在任务终态与 `host.poll` 之间有事件竞态（live.patch 在最后一次 poll 之后入队）。

- 决策：
  1. Host runtime 线程在 POSIX 上用 `pthread_attr_setstacksize(8MiB)` 创建（`pthread_create` 启动 `runtimeLoop`，失败回退 `std::thread`），保证 QuickJS 1MiB 逻辑栈预算不被平台默认小线程栈截断；Windows 仍走 `std::thread`（T5.4 再按平台调整）。原逻辑栈上限 `JsLimits.stackLimitBytes` 保持 1MiB 不变。
  2. `THINKING_SANITIZER=1` 编译定义（ASan/UBSan/TSan 配置自动添加）；`runtime/js/limits.h` 提供 `effectiveJsStackLimit(logicalBytes)`：逻辑预算仍为 1MiB，仅在 sanitizer 构建按 `kSanitizerStackScale=4` 放宽传给 `JS_SetMaxStackSize` 的原生字节数（8MiB 线程栈足以覆盖 4MiB）。`context.cpp`（step/module 求值）与 `sandbox/codemode.cpp` 使用该换算。
  3. 测试侧新增 `tests/support/timeout.h`：`scaledTimeout(ms)` 在 sanitizer 构建按 6× 放大**等待/轮询**上限（不改被测算子/超时语义与任何断言），用于 generation/inbox/compaction/reminders/subagent/e2e/chaos 的外部收敛等待；`runtime_coding_test.cpp` 在任务终态确认后额外非阻塞排空一次 `host.poll` 收集 live.patch，消除竞态。
- 影响：生产构建行为不变（1MiB JS 栈、正常等待上限）；Host 线程栈修复提升 macOS 正常构建可靠性；sanitizer 全量 ctest 71/71 绿（ASan/UBSan/TSan）。未改冻结日志/协议/扩展线格式。
