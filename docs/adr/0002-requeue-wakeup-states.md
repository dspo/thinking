# ADR 0002: requeue 允许从等待/睡眠状态唤醒

- 状态：已采纳（S2，解决规格冲突）
- 冲突：`docs/spec/log.md` §3.3 的 task 迁移表把 `requeue` 前置状态写成仅 `running`；但 `docs/spec/kernel.md` §4.4 与任务卡 T2.3 要求等待条件满足/睡眠到点后提交 `requeue` 把 `waiting/sleeping -> pending`。
- 决策：`requeue` 的前置状态为 `running | waiting | sleeping`，统一清空 `waitingOn`/`until` 并转 `pending`，保持 checkpoint/phase 缺省不变。`completing/done/failed/pending` 仍拒绝。其他迁移严格按 `log.md` §3.3 表。
- 理由：等待与睡眠必须有回到 `pending` 的已提交迁移，否则调度器无法重入；`running` 的 Yield 语义不变。该最小放宽被调度器唤醒测试覆盖。
