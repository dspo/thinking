# ADR 0019：Fork、父链视图投影、归档与视图性质

- 状态：接受（T5.2）
- 背景：`docs/spec/kernel.md` §8 要求 `forkSession`（新目录 header+仅 meta commit）、父链只读前缀继承（深度上限 16、父缺失 `parent_missing`）、历史前缀在视图/导出/上下文中合并；T5.2 还要 host `fork/listSessions/rename/archive`、CLI 对应与视图分页性质测试。

- 决策：
  1. **forkSession API/实现**：公开头 `include/thinking/session.h` 声明
     `thinking::forkSession(const SessionStore&, parentSessionId, atEntryId?, nowMs, newSessionId?) -> expected<string>`，实现在 `src/kernel/commit/fork.cpp`。复制父 `meta` 的 `title/cwd/writableRoots/accessMode/approvalMode`，写 `sessionId`（新 UUIDv7，冲突最多尝试 16 次）、`createdAt`、`parent`、`forkedFrom`（`atEntryId` 或父 `head`，无则 null）；仅提交一条 `doc meta`，不复制 entries/docs/tasks/agent。`atEntryId` 必须在父状态存在（`invalid_args`）；父不存在 `parent_missing`；父链深度（含新子）上限 16，超限 `parent_chain_too_deep`，环 `parent_chain_cycle`。
  2. **父链有效状态投影**（`src/kernel/view/projection_parent_chain.cpp` + `parent_chain.h`）：`effectiveSessionState(store, id)` / `composeEffectiveState(store, id, ownState)` 沿 `meta.parent` 只读打开父会话；若 `forkedFrom` 非空，将父链有效 entryOrder 中直到 `forkedFrom`（含）的前缀置于子条目之前；docs/tasks/effects/recipes 仅取子会话自身（fork 不继承 docs）。**ID 冲突最小解决**：前缀保留原始 entry id；与前缀冲突的子条目 id 确定性重映射为 `<id>@<childSessionId>`（必要时追加 `-N`）；子条目内 parentId 同步重映射，无 parent 的根子条目 parentId 接到前缀尾；子无 entry 时 head 取前缀尾，便于上下文投影从 head 延续父链。父缺失统一返回 `parent_missing`（打开/导出/fork）；递归超过 16 层返回 `parent_chain_too_deep`。序号/游标保持子会话自身 `state.seq` 与 entry.seq 原值（前缀条目保留父 seq）。
  3. **Host/CLI 接线**：
     - `openView`/`loadEarlier`/`fillGap`/`resume` 与 `emitAfterCommit` 的 view.commit、`buildSessionSnapshot`（generation 上下文）、`export` 均使用父链组合状态；这样 fork 的前缀在窗口合并、分页、导出与模型上下文中一致展开（父删除后均报 `parent_missing`）。
     - host `fork {session, atEntryId?}` → `{sessionId}`；`rename` 已有；新增 `archive {session}`：先 `abortSessionTree`（级联中止自身与子会话任务/live 标记），再写 `meta.archived=true`；`listSessions` 默认过滤 archived，`includeArchived:true` 时返回并标 `archived:true`；`pumpHostSessions` 跳过 archived 会话（不调度）。
     - CLI 新增 `fork <sessionId> [--at-entry ID]`（打印新 id）、`rename <sessionId> <title...>`、`archive <sessionId>`、`list [--all]`；`tests/cli_test.py` 覆盖。
     - 分页方法（`View::loadEarlier`/`View::fillGap`）拆分到 `src/kernel/view/pagination.cpp`（行为不变）。
  4. **测试**：
     - `tests/runtime_fork_test.cpp`：显式 entry/head fork、子仅 meta 与字段复制/新身份、有效视图前缀+子条目+ID 碰撞重映射、窗口跨父链、loadEarlier 到父前缀、export 展开前缀、父删除 openView/export/fork 均 `parent_missing`、深度 16 允许/超限拒绝；rename、archive（meta 标记、子任务 aborted、列表隐藏/`includeArchived`）、归档后新 pending task 不调度。
     - `tests/runtime_view_properties_test.cpp`：写线程逐条提交 60 条 + 主线程并发只读快照与 `ViewManager`：条目只增不改/ID 稳定/无重复；`commitEvent` 窗口滑出 dropped 与新 entry 互斥；before/loadEarlier 连续补齐；fillGap 与 seq 区间一致；resume 仅补未见；最终分页遍历覆盖全部无丢无重；并发第二 `openWritable` 返回 `session_busy`。
     - 更新 `runtime_commands_test`/`runtime_host_test`/`cli_test` 对 fork 已实现后的期望。
- 影响：kernel 新增 3 个实现文件与公开 forkSession；view/host 行为扩展（非 fork 会话零语义变化）；无日志/op/schema 变更。
