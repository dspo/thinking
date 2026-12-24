# ADR 0005：coding 工具桥、textfile 快照同步与 todo 工具

- 状态：接受（T4.4）
- 背景：`coding` 扩展的 Read/Write/Edit 需要与 C++ `textfile` hashline 快照库协作（seen 守卫 / Authored 不设限 / stale recovery），但 wasm/JS 扩展不能直接读 C++ 进程状态；且 Read 需要文件内容 tag 计算。
- 决策：
  1. `StepCtx` 增加纯函数 `tag32(content)`（调用 `thinking::edit::Tag`），供 coding 工具计算/核对 textfile doc 中的 tag（文本归一化 + XXH32 24bit 格式与 C++ 一致）。
  2. `SnapshotStore` 按 session 隔离；Host 在执行 `tool` 任务前从会话 `textfile` doc + journal 中的 `fs.read`/`fs.write`/`fs.edit` 结果重建快照（不读当前磁盘内容覆盖已读版本；authored/restricted seen 与 issued 由 journal/记录还原）。工具调用之间的 JS `ctx.session` 不保留 C++ 缓存；崩溃重启/多会话也由 doc+journal 重建，符合“无隐藏状态”。Edit 工具将 `fs.edit` 返回的新 tag/预览行写回 `textfile` doc；Read 透传 offset/limit 给 `fs.read`（`withTag` 在 C++ 侧对全文算 tag/总行数，journal 只落分片）。
  3. Host 效果桥扩展：`fs.*` 走 `FsProvider`（含 sandbox fence/deny），`process.exec` 走 `ProcessProvider`，stdout chunk 以 `live.patch` target `tools.<callId>.output`（`committed:false`）外发；参数/结果沿用既有 provider JSON 形状，effect journal 负责 class/hit/uncertain。
  4. `--THINKING-TODO--` 不再是虚拟路径：Read/Write/Edit 只按普通文件路径处理。TODO 计划改由 `todo_read`/`todo_write` 两个工具维护（`todo` 文档 schema `{v:1,todos,groups}` 对齐 pi-harness TodoFile；`todo_write` 校验/合并 groups、保留散件道、单 in_progress、完成记录字段；非法输入整批拒绝不写文档；旧 `{items}` 遗留形状读取时 coerce 成空计划为 `{v:1,todos:[],groups:[]}`）。两者复用 hashline 编号行/回执 helper 与 `textfile["todo"]` seen/authored 登记。
  5. read-image 仅允许 png/jpeg/gif/webp、≤2000×2000 与 ≤4.5MiB base64，返回 image content block；v1 不做 resize。
- 影响：仅 `StepCtx` 增量与 Host 效果接线；冻结的 tool 名/参数/entry/doc schema 不变。
