# 任务拆分与委托（Tasks）

> 把 `docs/plan.md` + `docs/spec/` 拆成可理解、可拆分、可委托、可验收的任务卡（T<阶段>.<序号>）。
> 每个任务卡读完即可独立开工；验收命令是硬门禁。

## 1. 规则

> 状态：S1–S5 全部任务完成（v0.1.0 发布，tag `v0.1.0`，2026-12-24）；最终验证见 `docs/handoff/S5.md` 与 `CHANGELOG.md`。


- **顺序**：按阶段 S1→S5；同阶段内按依赖列执行，无依赖者可并行委托（不同 worktree/分支）。
- **规模**：S（≤1 小时）/ M（半天内）/ L（可再拆成 2–3 个委托）。L 任务卡已给拆分建议。
- **验收**：任务卡的「验收」列出必须新增的测试名与命令；全部通过才可合入 `main`。
- **门禁**（每次合入前，见 `docs/spec/testing.md` §1）：`cmake --build build -j 8`、`ctest`、`bun test`、`bun run typecheck`、`python3 script/check-cpp-boundaries.py`、`script/lint-cpp.sh <files>`。
- **边界**：不修改已冻结规格（`docs/spec/`）的公共形状；若实现发现必须改规格，先改文档并在任务卡说明，再继续。
- **不做范围**：Qt/QML、宿主接入、旧 thinking.js 代码搬运（已明确已 port 项除外）。

## 2. 委托模板（粘贴给执行 agent）

```
你负责任务 <T#.# 标题>（仓库 ~/projects/dspo/thinking，main 直推无 MR）。
先读：AGENTS.md、AGENTS.instructions.md、.agents/skills/modern-cpp/SKILL.md、<任务卡「先读」列出的 spec>。
工作方式：可在 `git worktree` 独立分支完成，完成后 squash/快进合入 main。
范围与约束：<粘贴任务卡正文>
验收：完成「验收」列出的测试与命令并全部通过；报告改动文件、测试输出摘要、遗留问题。
不得：改动范围外的既有公开形状；跳过任何门禁。
```

## 3. 依赖总览

```
S1: T1.1 → T1.2 → T1.3 → T1.4 → T1.5 → T1.6
S2: T2.1 → T2.2 → T2.3 → T2.4 → T2.5 → T2.6 → T2.7 → T2.8 → T2.9
S3: T3.1 → T3.2 → T3.3 → (T3.4,T3.5,T3.6 可并行) → T3.7 → T3.8 → T3.9 → T3.10 → T3.12；T3.11 贯穿 T3.2–T3.8
S4: T4.0 → T4.1 → (T4.2,T4.3,T4.4 可部分并行) → T4.5–T4.13 → T4.14 → T4.15
S5: T5.1 → T5.2 → T5.3 → T5.4 → T5.5
```

## 4. 状态表（完成勾选）

### S1（`docs/tasks/S1.md`）
- [x] T1.1 内核骨架与公共基础（canonical JSON / hash / error / IDs）
- [x] T1.2 日志读写器（帧、crc、group commit、撕裂尾、只读）
- [x] T1.3 Op 词汇校验与提交构建器
- [x] T1.4 Fold 与 SessionState
- [x] T1.5 快照与打开算法
- [x] T1.6 迁移框架、只读纯净与混沌提交测试

### S2（`docs/tasks/S2.md`）
- [x] T2.1 Task 迁移 op 校验与 CAS
- [x] T2.2 TaskCatalog / StepRequest-Outcome 应用
- [x] T2.3 调度器、locks、时钟与 wakeState
- [x] T2.4 所有权、abort、completing 与跨会话等待
- [x] T2.5 Effect journal 与 onUncertain
- [x] T2.6 Signal 等待与审批 key helper
- [x] T2.7 Recipe 校验与上下文投影
- [x] T2.8 View 投影与 JSON 消息
- [x] T2.9 内核属性/混沌/真值表测试套件

### S3（`docs/tasks/S3.md`）
- [x] T3.1 Host 核心与线程模型
- [x] T3.2 QuickJS 池与 step 执行
- [x] T3.3 engine:* 模块桥
- [x] T3.4 fs 效应 provider + 围栏
- [x] T3.5 process / crypto / granted provider
- [x] T3.6 net provider
- [x] T3.7 llm-stream 核心（传输 + SSE + Anthropic）
- [x] T3.8 llm-stream OpenAI 两 wire + 回放 + 错误面
- [x] T3.9 C ABI 共享库 + 宿主命令/事件面
- [x] T3.10 CLI
- [x] T3.11 混沌/确定性测试（I3/I5）
- [x] T3.12 最小 TUI（bun:ffi + Ink）

### S4（`docs/tasks/S4.md`）
- [x] T4.0 扩展构建/注册表/加载/热更新
- [x] T4.1 `generation` 基础循环（mock SSE）
- [x] T4.2 `tool` 任务 + `approvals`
- [x] T4.3 inbox 队列（prompt/steer/follow_up）+ abort 接线
- [x] T4.4 `coding` 工具 + textfile doc + `todo_read`/`todo_write`
- [x] T4.5 `compaction`（阈值/microcompact/摘要/熔断）
- [x] T4.6 系统提示词九段 + project_context + skills + prompt doc
- [x] T4.7 `reminders`（budget/doom/maxTurns 0）
- [x] T4.8 重试/错误分类/streamedOutput/401
- [x] T4.9 Recipe 渲染与 bytesHash 回归（I4）
- [x] T4.10 `subagent`
- [x] T4.11 `codemode` + `spill`
- [x] T4.12 `mcp` 最小 + structured-output/title/usage/warming
- [x] T4.13 `providers-opencode` 接线
- [x] T4.14 完整 TUI
- [x] T4.15 端到端 + 重启混沌回归

### S5（`docs/tasks/S5.md`）
- [x] T5.1 导出（Markdown/JSONL）
- [x] T5.2 Fork 与多会话管理 + view 性质测试
- [x] T5.3 安装/消费封装与消费指南
- [x] T5.4 跨端构建与 CI（macOS/Linux/Windows + sanitizers）
- [x] T5.5 文档定稿、许可/致意、v0.1 tag 清单

## 5. 已完成的准备工作（不在任务列表内）

已 port 并可复用：`src/runtime/textfile`（hashline 套件 + C++ 边界收口）、`extensions/providers/opencode/*` + `tests/support/engine/*`（Bun 垫片与 12 个单测，可作为 `engine:*` 语义参考）、工程规约/skills/门禁脚本、MITNC-1.0 LICENSE。
