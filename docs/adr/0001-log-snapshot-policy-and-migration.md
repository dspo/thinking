# ADR 0001: 分层日志、Checkpoint/blob 与未发布单格式

- 背景：项目尚未发布，不需要兼容任何旧会话目录；持久化目标是在保持 append-only 日志/确定性 fold 的同时，避免大 effect、完整文档重写、全量快照双份保留导致的磁盘膨胀。
- 决策：
  1. **单一当前格式**：不设计格式版本升级、迁移器、旧 fixture 或兼容读取分支；未知/非法格式字段直接 fail-closed。未发布阶段破坏性格式变更直接替换实现与测试。
  2. **内容寻址 blob**：`kernel/log/blob.*` 将大字符串（≥1024 B）与序列化后大容器（≥4096 B）写入 `blobs/<xxh3_hex>`，日志/快照仅保存 `{"$blob","$size"}` 引用；重复读取内容自动去重，读取校验 hash，缺失/损坏 fail-closed；只读打开不创建 blob。
  3. **物理分层记录**：提交点改为 `commits-NNNNNN.log`（marker + descriptor + crc）；ops 分类记录到 `entries.log`、`tasks.log`（checkpoint 当前值固化 `tasks.json`）、`docs/{latest,history}/<name>.log`、`journals/<taskId>.jsonl`、`misc.log`。`read` 按 `(k,seq,i)` 组装 wire ops 并校验 crc；可写恢复清理未提交尾记录。
  4. **文档 delta 与历史策略**：`CommitBuilder` 将已有文档的 `DocOp` 编码为 `doc_patch` 字段级差分，`fold` 直接应用到当前文档值。`latest` 文档（`live`/`usage`/`inbox`/`routes`/`prompt`/`approvals`/`textfile`）checkpoint 时固化当前 JSON 并回收 tail delta；`rewindable` 文档（`meta`/`agent`/`todo`/扩展文档）保留 base+delta 历史流。
  5. **task-scoped effect journal**：effect 记录写入独立 `journals/<taskId>.jsonl`，仅活跃任务用于恢复/uncertain 重放；任务进入终态 `done`/`failed` 时在 `applyTask` 中退休删除该 `<taskId>:*` 记录，checkpoint 回收已消费 journal；大结果值经 blob 外置。
  6. **checkpoint 回收**：可写打开在提交/字节阈值达到时写一份 `snap-<seq>.snap`（默认 `keep=1`）、`base.json {"seq":seq}`，随后重写/回收旧 `commits-*.log`、固化 `tasks.json`/latest 文档、清理旧 tail journal，并按所有保留 snapshot 的引用集合 GC 无效 blob。只读打开不写盘、不清理、不截断。
  7. **瞬态事件与宿主读取缓存**：`ctx.emit` 只向 Host 事件队列推送瞬态 `{type:"event",name,payload}`，不再写成永久 transcript custom entry；Host 级 `GrantedReadCache` 按 `size+mtime` 复用 `granted.read`，写后失效。
- 影响：会话目录由 `header.json`、`commits-*.log`、分类记录（entries/tasks/docs/journals/misc）、`base.json`、单份 checkpoint、`blobs/` 组成；新会话不再产生几 MB 级重复 effect/文档/事件日志与双份全量快照。相关回归为 `kernel_storage_optimization_test`、`kernel_snapshot_test`、`runtime_granted_test` 及事件/混沌测试。
