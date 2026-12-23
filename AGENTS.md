# thinking — 协作与工程规约

独立仓库：本地 `~/projects/dspo/thinking`，发展期**直接在 `main` 上开发**（无 MR / PR 流程；GitHub 镜像后续再建）。
唯一设计事实源：[docs/plan.md](docs/plan.md)。

## 仓库边界

- **Thinking = C++23 + QuickJS 的 durable agent kernel**（日志/状态机/任务树/效应/信号/扩展/视图协议）。
- headless、**零 Qt / 零 Steer 依赖**；唯一 UI 依赖是 TUI 的 FTXUI（MIT），且 TUI 只消费公开 API / 视图协议，不写业务逻辑。
- 内核 `src/kernel/`：确定性状态机 + 存储，**零 QuickJS、零 libuv**。
- 运行时 `src/runtime/`：可弃 QuickJS 求值池 + 效应执行器（fs/process/net/llm-stream/mcp）+ ExecutionWorld 围栏。
- 扩展 `extensions/`：TS 编写（esbuild → JS bundle，内容寻址）。

## 技术红线

- 所用技术栈皆为免费商用授权；禁 GPL v3 传染性风险（核心依赖 quickjs-ng / libuv / simdjson / xxhash / libcurl / FTXUI 皆 MIT/BSD 系）。
- 不得抄袭开源 / 闭源 / 商业项目。参考 `pi` / `pi-durable` 的公开文档只取**设计哲学**，实现原创。
- **Clean-Room 隔离墙**（继承自原 thinking.js 仓）：涉及参考源码提炼的工作，主 agent（设计侧）= 只产抽象规格 / brief，不写实现代码；clean subagent（实现侧，未见参考源码）= 凭 brief 原创实现；衍生代码的小瑕疵交回 clean subagent 修。非衍生工作（纯文档、自有引擎实现）不受限。
- **数据即迁移**：日志格式、文档、signal、task 定义各自版本化；任何形状变更 = bump + 迁移函数 + 打开旧数据的迁移测试；未知版本 fail-closed。
- **前缀缓存不变量**（§20）：由 recipe + `bytesHash` 定理化——wire 字节是 `render(fold(log), recipe)` 的纯函数，字节不相等即失败。

## 代码品味（C++）

- C++23；现代惯用法：RAII + 智能指针表所有权、`std::span`、`std::expected`、`std::variant`、`enum class`、`std::scoped_lock`、`std::jthread`、`constexpr`、`[[nodiscard]]`、声明即初始化。
- QuickJS / libuv C ABI 互操作处：裸指针与引用计数必须 RAII 封装 + 所有权注释（`JS_DupValue`/`JS_FreeValue` owned vs borrowed）。
- 编译：`-Wall -Wextra -Wpedantic -Werror`；ASan / UBSan / TSan；无泄漏（`JS_FreeRuntime` gc 断言）。
- 注释中文可，风格与周边一致。

## 测试与门禁

- 七条不变量与各阶段退出条件见 `docs/plan.md` §4、§5。
- 构建：CMake ≥ 3.24 + Ninja + vcpkg（libuv / simdjson / xxhash / curl 等）；quickjs-ng 与 FTXUI 走 FetchContent 钉稳定版本。
- 交付前：`cmake --build build -j 8` 与 `ctest --output-on-failure` 绿；sanitizer 构建绿。

## 工作方式

- 无 MR：小步直接提交 `main`；阶段（S1–S5）是验收门，不是分支。
- 大块工作可派 subagent 在独立 worktree/branch 中完成，由主 agent 照单验收（完整性 / 正确性 / 安全 / 整洁 / 品味 / 不变量）后合入 `main`（squash 或快进），并回收 worktree/branch。
- 不留 follow-up：问题当场处理。
- 给用户的相关路径用绝对路径。
