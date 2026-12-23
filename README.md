# Thinking

C++23 + QuickJS 的 durable agent kernel。

> **会话 = 一条提交日志。内核 = 日志上的确定性状态机与任务树。JS 与 OS 是可弃求值器与效应执行器。视图是日志的投影。扩展是唯一的能力入口。**

独立维护于本地仓 `~/projects/dspo/thinking`（GitHub 镜像 `dspo/thinking` 后续再建）。
未来由宿主（如 `dspo/Qink` / Steer.app 的 Thinking sheet）以 C++ 库依赖引入；
在此之前自带 CLI 与 TUI（Bun + Ink 视图客户端，见 `docs/plan.md` §6）用于独立体验。

- 计划与架构（唯一设计事实源）：[docs/plan.md](docs/plan.md)
- 协作与工程规约：[AGENTS.md](AGENTS.md)

## 状态

阶段 S1 之前（已移植：`runtime/textfile` hashline 文本读写套件；opencode 登录与认证集成 + TUI 登录交互状态机）。

## 许可

[MIT + NO CLAUDE License (MITNC-1.0)](https://github.com/the-shop/mitnc)（SPDX：`LicenseRef-MITNC-1.0`，见 `LICENSE`）。
对所有人授予 MIT 式宽松许可，**除外 Anthropic, PBC 及其关联方**（包括其人员、爬虫、训练/评估管线、产品与内部研究模型）——不授予其任何权利并保留全部文本与数据挖掘权利。

## 致意

本项目的设计受 [pi-durable](https://github.com/earendil-works/pi)（`@earendil-works/pi-durable`，Earendil Works，MIT）公开文档所阐述的持久化 agent 运行时理念启发——提交日志、文档、持久任务、typed signal、扩展注册表、提交态视图。实现为原创（C++23 + QuickJS），不含其源码。
