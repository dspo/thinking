# Thinking

C++23 + QuickJS 的 durable agent kernel。

> **会话 = 一条提交日志。内核 = 日志上的确定性状态机与任务树。JS 与 OS 是可弃求值器与效应执行器。视图是日志的投影。扩展是唯一的能力入口。**

独立维护于本地仓 `~/projects/dspo/thinking`（GitHub 镜像 `dspo/thinking` 后续再建）。
未来由宿主（如 `dspo/Qink` / Steer.app 的 Thinking sheet）以 C++ 库依赖引入；
在此之前自带 CLI 与基于 [FTXUI](https://github.com/ArthurSonzogni/FTXUI) 的轻量 TUI 用于独立体验。

- 计划与架构（唯一设计事实源）：[docs/plan.md](docs/plan.md)
- 协作与工程规约：[AGENTS.md](AGENTS.md)

## 状态

阶段 S1 之前（仅文档）。

## 许可证

待定（待负责人拍板；倾向 MIT，与 QuickJS / libuv / simdjson / xxhash / FTXUI 等依赖的 MIT/BSD 许可兼容）。
