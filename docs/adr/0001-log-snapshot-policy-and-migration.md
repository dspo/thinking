# ADR 0001: 分层日志、Checkpoint/blob 与未发布单格式

- 背景：项目尚未发布，不需要兼容任何旧会话目录；持久化目标是在保持 append-only 日志/确定性 fold 的同时，避免大 effect、完整文档重写、全量快照双份保留导致的磁盘膨胀。
- 决策：
  1. **单一当前格式**：不设计格式版本升级、迁移器、旧 fixture 或兼容读取分支；未知/非法格式字段直接 fail-closed。未发布阶段破坏性格式变更直接替换实现与测试。
  2. **内容寻址 blob**：`kernel/log/blob.*` 将大字符串（≥1024 B）与序列化后大容器（≥4096 B）写入 `blobs/<xxh3_hex>`，日志/快照仅保存 `{"$blob","$size"}` 引用；重复读取内容自动去重，读取校验 hash，缺失/损坏 fail-closed；只读打开不创建 blob。
  3. **物理分层记录**：提交点改为 `commits-NNNNNN.log`（marker + descriptor + crc）；ops 分类记录到 `entries.log`、`tasks.log`、`docs/<name>.log`、`journals/<taskId>.jsonl`、`misc.log`。`read` 按 `(k,seq,i)` 组装 wire ops 并校验 crc；可写恢复清理未提交尾记录。
  4. **文档编码由文档定义声明**：`kernel/state/doc.h` 的 `DocCatalog` 为核心文档逐一声明 `Full`/`Delta` 编码；扩展在 `ExtensionDefinition.documents` 中声明私有文档编码，`applyRegistry` 装入 `SessionStore`。`CommitBuilder` 只按声明执行：`Delta` 时把已有文档的 `DocOp` 编码为 `doc_patch` 字段级差分（非对象值或 `{}` 空差分是无损的），`Full` 时保留完整 `doc`。`fold` 对所有文档纯函数应用，不按文档名硬编码规则。所有文档均为当前值语义；暂不实现 rewindable 历史，等 as-of/fork 文档读取有真实消费方后再按定义声明。
  5. **task-scoped effect journal**：effect 记录写入独立 `journals/<taskId>.jsonl`，仅活跃任务用于恢复/uncertain 重放；任务进入终态 `done`/`failed` 时在 `applyTask` 中退休删除该 `<taskId>:*` 记录，checkpoint 回收已消费 journal；大结果值经 blob 外置。
  6. **快照只存可变状态与唯一转录存储**：`entries.log` 仅追加、不随 checkpoint 重写，是 entry 的唯一持久存储；`snap-<seq>.snap` 只存 `docs/tasks/effects/signals/recipes/counters` + `stateHash` + `entriesHash`（打开时用已加载的 entries 校验，失配跳过）。checkpoint 写 `base.json {"seq":seq}` 后回收旧 `commits-*.log`、tail `tasks.log`/`misc.log`/`docs/`/`journals/`（entry 由快照+entries.log 承担，不再写 `tasks.json`/`docs/*.json`/历史目录等无读取方文件），并按保留 snapshot 与记录文件引用集合 GC blob。只读打开不写盘、不清理、不截断。`keep=1` 下快照损坏且 `baseSeq>0` 时，可写打开保持 fail-closed（`log_corrupt`），`openReadOnly(..., allowDegraded=true)` 才提供降级模式：仅从 `entries.log` 重建 transcript（`Session::degraded()==true`），供显式导出命令使用，不加载可变状态、不执行任务、不允许写入；默认只读打开与父链/fork/视图等调用方仍返回 `log_corrupt`，缓存不把降级状态交给默认/可写打开。
  7. **group commit 与 fsync 协议**：一次 group commit 批内先聚合写入所有受影响的分类记录文件（每文件一次 `write`），`fsync=true` 时每个受影响记录文件 flush 一次，随后再写全部 marker 行并 flush marker 段；`fsync=false` 关闭全部 fsync（普通进程崩溃一致性）。marker 落盘仍是提交点。
  8. **瞬态事件与宿主读取缓存**：`ctx.emit` 只向 Host 事件队列推送瞬态 `{type:"event",name,payload}`，不再写成永久 transcript custom entry；Host 级 `GrantedReadCache` 按 `size+mtime` 复用 `granted.read`，写后失效。
- 影响：会话目录由 `header.json`、`commits-*.log`、`entries.log`/`tasks.log`/`misc.log`、`docs/<name>.log`、`journals/<taskId>.jsonl`、`base.json`、单份 checkpoint、`blobs/` 组成；新会话不再产生几 MB 级重复 effect/文档/事件日志、双份全量快照或无人读取的当前值/历史文件。相关回归为 `kernel_storage_optimization_test`、`kernel_snapshot_test`、`runtime_granted_test` 及事件/混沌测试。
