# ADR 0001: Checkpoint/blob 存储策略与未发布单格式

- 背景：项目尚未发布，不需要兼容任何旧会话目录；持久化目标是在保持 append-only 日志/确定性 fold 的同时，避免大 effect、完整文档重写、全量快照双份保留导致的磁盘膨胀。
- 决策：
  1. **单一当前格式**：不设计格式版本升级、迁移器、旧 fixture 或兼容读取分支；未知/非法格式字段直接 fail-closed。未发布阶段破坏性格式变更直接替换实现与测试。
  2. **内容寻址 blob**：`kernel/log/blob.*` 将大字符串（≥1024 B）与序列化后大容器（≥4096 B）写入 `blobs/<xxh3_hex>`，日志/快照仅保存 `{"$blob","$size"}` 引用；重复读取内容自动去重，读取校验 hash，缺失/损坏 fail-closed；只读打开不创建 blob。
  3. **文档 delta**：`CommitBuilder` 将已有文档的 `DocOp` 编码为 `doc_patch` 字段级差分写入日志，`fold` 直接应用到当前文档值；状态始终只保留当前文档值，不累积完整旧版本历史。
  4. **task-scoped effect journal**：effect 记录仍用于活跃任务恢复/uncertain 重放，但任务进入终态 `done`/`failed` 时在 `applyTask` 中退休删除该 `<taskId>:*` 记录；大结果值经 blob 外置。
  5. **checkpoint 回收**：可写打开在提交/字节阈值达到时写一份 `snap-<seq>.snap`（默认 `keep=1`）、`base.json {"seq":seq}`，随后删除旧 `log-*.seg` 并按所有保留 snapshot 的引用集合 GC 无效 blob；`LogReader` 以 `baseSeq` 跳过/清理旧段。只读打开不写盘、不清理、不截断。
  6. **瞬态事件**：`ctx.emit` 只向 Host 事件队列推送瞬态 `{type:"event",name,payload}`，不再写成永久 transcript custom entry。
- 影响：会话目录由 `header.json`、`log-*.seg`、`base.json`、单份 checkpoint、`blobs/` 组成；新会话不再产生几 MB 级重复 effect/文档/事件日志与双份全量快照。相关回归为 `kernel_storage_optimization_test`、`kernel_snapshot_test` 及事件/混沌测试。
