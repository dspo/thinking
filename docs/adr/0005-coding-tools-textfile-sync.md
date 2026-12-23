# ADR 0005：coding 工具桥、textfile 快照同步与 todo 虚拟路径

- 状态：接受（T4.4）
- 背景：`coding` 扩展的 Read/Write/Edit 需要与 C++ `textfile` hashline 快照库协作（seen 守卫 / Authored 不设限 / stale recovery），但 wasm/JS 扩展不能直接读 C++ 进程状态；且 Read 需要文件内容 tag 计算。
- 决策：
  1. `StepCtx` 增加纯函数 `tag32(content)`（调用 `thinking::edit::Tag`），供 coding 工具计算/核对 textfile doc 中的 tag（文本归一化 + XXH32 24bit 格式与 C++ 一致）。
  2. Host 在执行 `tool` 任务前，从会话 `textfile` doc 重建进程内 `SnapshotStore`（Reset 后按每个 path 读取当前文件内容：authored→`RecordWritten`，restricted→`RecordText`+`RecordSeenLines`）。工具调用之间的 JS `ctx.session` 不保留 C++ 缓存；崩溃重启/多会话也由 doc 重建，符合“无隐藏状态”。Edit 工具将 `fs.edit` 返回的新 tag/预览行写回 `textfile` doc。
  3. Host 效果桥扩展：`fs.*` 走 `FsProvider`（含 sandbox fence/deny），`process.exec` 走 `ProcessProvider`，stdout chunk 以 `live.patch` target `tools.<callId>.output`（`committed:false`）外发；参数/结果沿用既有 provider JSON 形状，effect journal 负责 class/hit/uncertain。
  4. `--THINKING-TODO--` 是 Read/Write 工具保留虚拟路径：Read 输出 todo doc JSON；Write 校验 `{items:[{id,text,status:todo|doing|done}]}`（id 非空唯一），非法返回 isError 且不写 todo doc；合法写入 `todo` doc。
  5. read-image 仅允许 png/jpeg/gif/webp、≤2000×2000 与 ≤4.5MiB base64，返回 image content block；v1 不做 resize。
- 影响：仅 `StepCtx` 增量与 Host 效果接线；冻结的 tool 名/参数/entry/doc schema 不变。
