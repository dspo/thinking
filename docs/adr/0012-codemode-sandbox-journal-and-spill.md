# ADR 0012：`codemode` 沙箱/子 journal、取消传播与 `spill`

- 状态：接受（T4.11）
- 背景：`extensions.md` §2.4/§2.7 要求独立 QuickJS 沙箱执行脚本、嵌套工具调用成为 `<parentKey>#<ordinal>` 子 journal、虚拟时钟/种子随机、超时与 abort 取消；超长工具输出落覆盖 artifacts 并可 `spill_read`。

- 决策：
  1. `src/runtime/js/sandbox/{codemode.h,codemode.cpp,prelude.js}`：独立 QuickJS runtime（内存 256MiB、栈 1MiB、InterruptHandler 检查 deadline 与外取消；默认/最大超时 600000ms）。`prelude.js` 只暴露 `tools.<name>`、`text/image`、`store/load`、`console.log`、`describeTool/describeNamespace`；Date.now/Math.random 绑定虚拟时钟与由外层 effect key 派生的种子随机。`runCodemode` 异步执行脚本并泵完 promise jobs，返回 `{output,calls,logs}`，其中 calls 记录 `{name,argsDigest(sha256 前16位),status:"ok"|"error"|"uncertain"}`。
  2. `codemode` 工具 `execute` 以 `ctx.effect("codemode.exec", ..., {class:"idempotent"})` 运行沙箱：外层 idempotent 使崩溃可重跑脚本；工具定义 `replay.class=atMostOnce` 保留审批/安全语义。Host `performCodemodeEffect` 以当前外层 effect key 派生 `childKey=<key>#<ordinal>`：pure/idempotent 嵌套调用把 `{tool,argsDigest,result}` 作为 effect result 提交（无 intent，崩溃重跑重新执行）；atMostOnce 嵌套调用先提交 intent（kind=`tool:<name>`，args=实参），成功提交 result，已有 intent 无 result 的恢复路径提交并返回 `{output:"effect_uncertain",isError:true,details:{uncertain:true,code:"effect_uncertain"}}`。同 ordinal 的已有记录工具/参数摘要不匹配即返回 `codemode_replay_diverged` 并中止整段脚本。嵌套工具通过独立 JS step 直接执行其扩展实现并直连 Host 效应，不额外产生 task/journal（整次嵌套调用的结果由 childKey 保护）；其 draftOps 与 child result 同批提交。
  3. `store/load` 通过 `x.codemode.store` 文档持久化（沙箱内为会话级 JSON KV；effect 结果带最终 store，`codemode` 工具写回文档）。
  4. 取消：Host `abort` 命令在获取命令锁前设置线程安全的 session 级 cancel 标记；沙箱 InterruptHandler 与嵌套 `ProcessProvider`（20ms poll）均检查该标记与 codemode deadline，取消后 nested Bash 进程组被杀。`runSessionPass` 在步骤返回后若发现 cancel 标记则丢弃该 step outcome 并退出本次泵，把 abort 提交留给随后拿到命令锁的 `abort` 命令（既避免写半截结果，也保持现有单运行时线程/命令锁模型）。`ctx` evaluateScript 的 `g_state` 改为保存/恢复前值以支持 Host 效果内嵌套 JS step。
  5. `spill`：`afterTool` wrap 对普通工具输出（跳过 `spill_read` 自身）在字符数超过阈值（默认 30000，可被 `agent.spillMaxInlineChars` 或 `x.spill.maxInlineChars` 覆盖）时，通过 idempotent `fs.write` 写入 `<sessionDir>/artifacts/<sha256(output)[:16]>.txt`，tool_result 保留前阈值字符并追加 `\n[output spilled to artifact <id>; use spill_read(id, offset, limit)]`；成功 details 标 `spillId/spillChars`，失败保留原文并标 `details.spillFailed=true`（同时写入 tool task result 与 tool_result entry body）。`spill_read`（pure/readOnly）校验 16 位 hex id 后用 `fs.read` 按 offset/limit 行切片读取 artifact。`buildSessionSnapshot` 注入 `sessionDir` 供扩展定位 artifact。
  6. `tool@1.0.0` 的 `Done.result` 与 `tool_result` entry body 透传 `details`（模型可见投影仍只用 content）。

- 影响：新增 `codemode`/`spill` 扩展与 `runtime_codemode`/`runtime_spill` 测试；`extensions/tool` 透传 details、spill wrap；Host abort 增加取消前置标记与嵌套 JS 重入恢复；tick 更新内建工具清单（prompt 内建工具 11 个）。核心 op 形状/日志不新增字段。
