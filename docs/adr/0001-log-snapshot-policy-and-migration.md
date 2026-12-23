# ADR 0001: 日志快照策略与格式迁移边界（S1，D12）

- 状态：已采纳（S1）
- 背景：`docs/plan.md` D12 将快照频率/保留策略留给实现决定；`docs/spec/log.md` §5–§6 冻结了快照格式与迁移语义。S1 需要可测的默认策略与 v0 fixture 迁移通路。

## 决策

1. 快照触发：可写打开时，若 `state.seq` 距最近有效快照达到 `256` 个提交（`SnapshotConfig.intervalCommits`）或日志段累计 ≥ `8 MiB`（`SnapshotConfig.bytesThreshold`），写 `snap-<seq>.snap`；已有同一 `seq` 的有效快照不重写。
2. 保留：可写打开时只保留序号最大的 `2` 份 `snap-*.snap`（`SnapshotConfig.keep = 2`），删除更旧的；只读打开绝不清理、不写快照、不截断、不建 `write.lock`。
3. 打开回退：按 `seq` 降序选择第一个 JSON/字段/`stateHash`/`state.seq`/`seq ≤ 日志尾` 均通过的快照，再从该快照 `foldFrom` 其后的提交；任何快照校验失败跳过并尝试下一个，全部失败则全量折叠。快照只是加速，不猜测坏状态。
4. 迁移：`MigratorRegistry` 保管 `N → N+1` 纯函数链，作用于已解码的 `LogHeader` + `LogCommit`（内存 records）；当前最新 `format = 1`。`readHeader` 接受非负 `format`，`LogReader` 拒绝超前格式（fail-closed `unsupported_format`），`Session` 打开时统一走迁移链；缺链/未来格式/迁移器未推进版本均显式报错。
5. v0 fixture 使用同帧 JSON 封套 + legacy op `legacy_doc`，由测试注册的 `0 → 1` 迁移器在内存中改写为 v1 `doc` op；旧文件不改写。可写打开旧格式时可在迁移后的内存状态上写当前格式快照，旧段/头保留；迁移器需对已迁移 op 幂等（当前 v0→v1 仅改写 `legacy_doc`）。这满足「旧段保留、不原地改写、可写快照」且不引入混合帧解析复杂度。

## 理由与后果

- 策略仅 2 个常量，确定性、易测；读写打开行为严格分离，满足 I6。
- 迁移以记录为单位、在折叠前运行，后续日志编码变更可在同一入口增加 v1→v2；当前不引入额外元数据文件。
- 旧格式可写打开后的日志头仍为旧 `format`，新提交为当前 op 词汇；下次打开会再次跑迁移链，因此迁移器必须幂等，或在未来引入格式边界标记（届时 bump 版本 + 迁移 + 测试）。
