# ADR 0016：端到端与重启混沌测试基础设施（mock wire / 真实 kill 重启 / fixture）

- 状态：接受（T4.15）
- 背景：T4.15 要求 mock SSE 多轮（prompt→Read/Edit→审批→steer→compaction→continue）、在 generation/tool/approval-wait/subagent/codemode 执行中 kill 后重开续跑、I4 回归与 `runFailure` 枚举可复现，并补 `tests/fixtures/sessions/`。

- 决策：
  1. **mock wire**：`tests/e2e/mock_wire.ts` 提供可复用 Bun mock（`anthropicText`/`anthropicToolUse`/`createMockWire`；独立运行打印 `MOCK_WIRE_URL`），默认脚本覆盖 Read→Edit→steer→摘要→after compact 与空应答/404；`tests/e2e/mock_wire.test.ts` 验证 SSE 形状与脚本路由。C++ e2e 测试内嵌等价本地 `MockSseServer`（无外部端口/进程依赖，headless）。
  2. **e2e 多轮**：`tests/e2e/e2e_agent_test.cpp` 使用完整 builtin manifest、ask 审批与真实 coding 工具。mock server 从第 2 次请求的 Read tool_result 中提取 `<abs#TAG>` 并动态生成合法 hashline Edit patch；审批 waiting 期间入队 steer；allow 后验证 Edit 落盘、steer user entry 顺序/inbox delivered、第 3 请求同时含 tool_result 与 steer、live idle；手动 `compact` 复核摘要请求/compaction entry；随后 `after compact` 第四轮继续且每轮 recipe `bodyHash == xxh3_hex(实际请求字节)`（本场景 I4 4 轮全等，配合 `runtime_recipe_bytes_test` 全场景）。另建空应答/404 场景复核 `runFailure="nothing_to_answer"` / `"no_model"`（其余枚举由 inbox/resilience/reminders 覆盖）。
  3. **真实 kill 重启**：`tests/e2e/chaos_restart_test.cpp` 以父进程 mock server + 子进程运行 Host，通过可观察边界（server 已收到请求、Bash 已 touch marker、pendingGate 已落 live doc）后 `SIGKILL` 子进程，再在同 sessionsRoot 重建 Host 验证续跑：
     - generation：请求中 kill → 重启后 task attempt 递增、同 prompt 重发、assistant `gen recovered`、recipe hash 匹配实际请求；
     - tool：Bash（atMostOnce）执行中 kill → 重启后 intent 无 result 推导 uncertain 不重跑（计数文件仅一次），tool_result 带 `effect_uncertain`，generation 继续下一请求；
     - approval-wait：pendingGate 落盘后 kill → 重启 gate key/工具仍存在，approve 后 Write 执行并完成；
     - subagent（background dispatch）：子会话 generation 请求中 kill → 重启后子会话与父会话各自恢复，子 assistant/父 signal/background subagent task/父回复收敛；
     - codemode：嵌套 `tools.Bash` 已 touch marker 后 kill → 重启脚本重跑时子 effect key `<outer>#0` 命中 intent→uncertain 不重复执行，codemode 输出 `cm:effect_uncertain:true`，generation 继续。
     - 子进程采用 `fork` 后立即 `execv` 重新执行测试二进制（`--chaos-child` 模式）而非在 fork 子进程里直接调用运行时，规避 macOS 多线程 `fork()` 后 Objective-C/Swift 运行时初始化崩溃；monkey server `send` 使用 `MSG_NOSIGNAL` 忽略已 kill 连接。
  4. **fixture**：`tests/fixtures/sessions/basic/` 为 v1 会话 fixture（header format 1 + seq1 meta doc + seq2 agent doc，无 write.lock/snapshot），供只读/导出/视图测试复用；`README.md` 说明字段与只读约定。
- 影响：新增 ctest 目标 `e2e_agent`、`chaos_restart`（共 71 个 ctest）与 Bun 测试（84 个）；不改冻结规格或产品代码形状。
