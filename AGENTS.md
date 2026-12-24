# thinking — 协作与工程规约

独立仓库：本地 `~/projects/dspo/thinking`，发展期**直接在 `main` 上开发**（无 MR / PR 流程；GitHub 镜像后续再建）。
唯一设计事实源：[docs/plan.md](docs/plan.md)。**C++ 工程规约（必须遵守）：[AGENTS.instructions.md](AGENTS.instructions.md)。**
编码前先读 `.agents/skills/modern-cpp/SKILL.md`（Qt/QML 专题 skill 不适用于本仓）。

## 仓库边界

- **Thinking = C++23 + QuickJS 的 durable agent kernel**（日志/状态机/任务树/效应/信号/扩展/视图协议）。
- headless、**零 Qt / 零 Steer 依赖**、C++ 核心零 UI 依赖（只暴露 C++ 公开头与 C ABI 门面）；TUI 是 `src/demo/` 下的 **C++23 + RTXUI** 单进程参考/演示客户端（默认已接线 `thinking::runtime` 的 Host 命令/事件通道与视图协议；`--demo` 仅 mock UI 冒烟；本仓不将 TUI 作为生产级交付物），不写业务逻辑。旧 Bun + Ink TUI 已删除（ADR 0024）。
- 内核 `src/kernel/`：确定性状态机 + 存储，**零 QuickJS、零 libuv**。
- 运行时 `src/runtime/`：可弃 QuickJS 求值池 + 效应执行器（fs/process/net/llm-stream/mcp）+ ExecutionWorld 围栏。
- 扩展 `extensions/`：TS 编写（esbuild → JS bundle，内容寻址）。

## 技术红线

- 所用技术栈皆为免费商用授权；禁 GPL v3 传染性风险（核心依赖 quickjs-ng / libuv / simdjson / xxhash / libcurl 皆 MIT/BSD 系；TUI 侧 RTXUI 为 MIT）。
- 不得抄袭开源 / 闭源 / 商业项目。
- **语义出处，非逐行移植**：机制与状态机的语义对齐参考实现的公开文档/行为，实现原创，不拷贝其源码。
- **提及克制**：代码、注释与普通文档中不堆砌参考项目的名称；只在解释关键设计决策时可引用出处；项目 `README.md` 致意。
- **数据即迁移**：日志格式、文档、signal、task 定义各自版本化；任何形状变更 = bump + 迁移函数 + 打开旧数据的迁移测试；未知版本 fail-closed。
- **前缀缓存不变量**（§20）：由 recipe + `bytesHash` 定理化——wire 字节是 `render(fold(log), recipe)` 的纯函数，字节不相等即失败。

## 代码品味（C++）

- 严格遵守 [AGENTS.instructions.md](AGENTS.instructions.md)（C++23 Minus 子集、隔离边界 BND-SYS/BND-FFI、严格警告、`.clang-format`/`.clang-tidy`、边界守卫 `script/check-cpp-boundaries.py` 与 `script/lint-cpp.sh`）。
- QuickJS / libuv C ABI 互操作处：裸指针与引用计数必须 RAII 封装 + 所有权注释（`JS_DupValue`/`JS_FreeValue` owned vs borrowed）。
- 编译：`thinking_enable_strict_warnings` 全量警告集 + `-Werror`；ASan / UBSan / TSan；无泄漏（`JS_FreeRuntime` gc 断言）。
- 注释中文可，风格与周边一致。

## 测试与门禁

- 七条不变量与各阶段退出条件见 `docs/plan.md` §4、§5。
- 构建：CMake ≥ 3.24 + Ninja + vcpkg（libuv / simdjson / xxhash / curl / sqlite3 等）；quickjs-ng 与 RTXUI（v0.1.5）走 FetchContent 钉稳定版本；Bun 仅用于扩展构建与 TS 测试（`bun test`）。
- 交付前：`cmake --build build -j 8`、`ctest --output-on-failure`、`python3 script/check-cpp-boundaries.py`、`script/lint-cpp.sh` 全绿；sanitizer 构建绿。

## 工作方式

- 无 MR：小步直接提交 `main`；阶段（S1–S5）是验收门，不是分支。
- 大块工作可派 subagent 在独立 worktree/branch 中完成，由主 agent 照单验收（完整性 / 正确性 / 安全 / 整洁 / 品味 / 不变量）后合入 `main`（squash 或快进），并回收 worktree/branch。
- 不留 follow-up：问题当场处理。
- 给用户的相关路径用绝对路径。
