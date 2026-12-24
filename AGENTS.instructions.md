# Thinking 工程规约（C++23 Subset）

> 本文件是从 `dspo/Steer.app` 的 `AGENTS.instructions.md` 裁剪而来的 C++ 规约事实源（去除 Qt/QML 部分）。
> 所有 agent 编码、评审与提交前必须先遵守本文件；编码前先读 `.agents/skills/modern-cpp/SKILL.md`。
> 第三方/外部依赖（FetchContent、vcpkg、QuickJS、RTXUI 等）不受本规约约束（经 SYSTEM include 隔离警告）。TUI 为 C++23 + RTXUI（见 §3，已接线真实 Host；`--demo` 保留 mock UI 回归）。

---

## 1. 自动化工具链

### 1.1 CMake 编译配置

- 标准：**C++23**，`CMAKE_CXX_STANDARD 23`、`CMAKE_CXX_STANDARD_REQUIRED ON`、`CMAKE_CXX_EXTENSIONS OFF`。
- `CMAKE_EXPORT_COMPILE_COMMANDS ON`（供 `clang-tidy` 与编辑器使用）。
- 严格警告（仅项目目标，经 `cmake/ThinkingStrictWarnings.cmake` 的 `thinking_enable_strict_warnings(<target>…)` 统一施加，第三方目标不施加）：
  - GCC/Clang：`-Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wold-style-cast -Wcast-align -Woverloaded-virtual -Wconversion -Wsign-conversion -Werror`
  - MSVC：`/W4 /permissive- /WX`
- 所有第三方头文件目录（FetchContent、vcpkg、quickjs）对消费方必须标记为 `SYSTEM`，不得让第三方头文件警告污染项目门禁。
- 门禁：项目自身源码在 `-std=c++23` 下零警告（`-Werror` 已启用）。

**异常与 RTTI**：不关闭例外、不关闭 RTTI。项目业务逻辑不得用 C++ 异常做控制流；业务代码禁 `throw`/`try`/`catch`（隔离边界见 §2.4）。

### 1.2 `.clang-format`

根目录 `.clang-format`（自 Steer.app 搬运）：Google 基线、`IndentWidth: 4`、`ColumnLimit: 100`、指针/引用右对齐、`AccessModifierOffset: -4`、`ReflowComments: false`、`SortIncludes: CaseSensitive`、`Standard: Latest`。
只对本次改动行执行格式化；全仓一次性格式化必须单独提交。

### 1.3 `.clang-tidy`

根目录 `.clang-tidy`（自 Steer.app 搬运，HeaderFilterRegex 适配为 `.*/(src|tui|tests)/.*`）：启用 `bugprone-*`、`cppcoreguidelines-*`、`google-*`、`modernize-*`、`performance-*`、`readability-*`，排除项与 Steer.app 同源（逐条理由见该文件与 Steer 主规约 §1.3：与既有风格冲突的纯风格偏好、低层 C/FFI 结构冲突、工具误报等）。
`CheckOptions` 保留命名目标（`CamelCase` / `camelBack` / 成员 `m_` / 常量 `kCamelCase`）；既有移植代码存量命名不强改，新增代码遵守。

### 1.4 门禁入口

- `script/check-cpp-boundaries.py`：C++ 隔离边界守卫（§2.4），扫描 `src/` 的生产 C++，业务代码禁止 `try/catch/throw`、直接 `JS_*Opaque`、裸 `new/delete`、`reinterpret_cast`（隔离边界目录与测试除外）。
- `script/lint-cpp.sh`：面向变更文件执行 `clang-format --dry-run --Werror` 与 `clang-tidy -p build`（需 `build/compile_commands.json`）。工具自动发现 LLVM 22（Homebrew `llvm@22`、PATH、`/usr/lib/llvm-22`、`xcrun` 兜底），可用 `CLANG_FORMAT` / `CLANG_TIDY` 覆盖；`LINT_CPP_BASE=<rev>` 指定比较基线（缺省 `main`）。
- 提交前：`cmake --build build -j 8`、`ctest --output-on-failure`、`python3 script/check-cpp-boundaries.py`、`script/lint-cpp.sh` 全绿。

---

## 2. “C++23 Minus” 语言子集

把 C++23 当作「带命名空间、RAII、强类型、`std::expected` 和轻量泛型的 C」；禁止隐式、晦涩、危险的特性。

### 2.1 允许并鼓励

- `std::expected<T, E>` / `std::optional<T>`：可恢复错误与可空返回的标准表达，取代异常与输出参数错误码。
- `std::span<T>` / `std::string_view`：非拥有、零拷贝视图。
- `std::format`：类型安全格式化；`std::print` / `std::println` 仅在工具链提供 `<print>` 的纯 C++ 目标使用。
- `std::unreachable()`：穷尽 `enum class` 的 `switch` 默认分支。
- 指定初始化器：`{ .field = value }`。

### 2.2 严格禁止（隔离边界例外见 §2.4）

1. **禁止用 C++ 异常做业务控制流**：业务代码禁止 `throw`；禁止 `try/catch`（系统/标准库/第三方可能抛异常的边界调用经隔离适配层转 `std::expected`）。
2. **禁止协程**：`co_await` / `co_yield` / `co_return`。
3. **禁止复杂模板元编程与 `deducing this` 技巧**：无 SFINAE / 复杂 `enable_if` / 递归可变参数模板 / CRTP；模板保持简单直接。
4. **禁止 C++ Modules**：不用 `import` / `.ixx`；统一 `#include` + `#pragma once`。
5. **禁止多重实现继承**：最多继承一个具体基类；多重继承仅允许纯抽象接口（全纯虚、零数据成员）。
6. **禁止自定义运算符重载**：除值类型比较 `==` / `<=>` 与标准库辨识的 RAII deleter/functor 外不重载。
7. **禁止 C 风格转换与 `reinterpret_cast`**：使用 `static_cast`；仅允许在隔离的 FFI/字节缓冲边界（§2.4）使用 `reinterpret_cast`。
8. **禁止非 const 引用参数 `T&`**：输出/输入输出参数显式传指针 `T*`；只读输入按值（基本类型/视图）或 `const T&` 传递。
9. **禁止用预处理宏表达逻辑/常量**：用 `constexpr` / `consteval` / `enum class` / inline 函数代替 `#define`。

### 2.3 内存与所有权

1. **显式所有权**：非堆对象优先值语义；堆对象必须用 `std::unique_ptr<T>`；`std::shared_ptr` 仅在确有跨线程/异步共享生命周期且无法以所有权转移表达时使用。
2. **RAII 一切**：业务逻辑禁止裸 `new` / `delete`；FFI/JS opaque 所有权移交是仅有的隔离例外（§2.4）。

### 2.4 隔离边界（唯一允许例外的地方）

所有例外必须满足：**在边界单元内集中实现、对外暴露符合规约的安全接口、业务层调用时看不出例外**。禁止在调用点用注释/NOLINT 逐个打补丁。

| 边界 ID | 隔离位置 | 允许项 | 对外形态 |
| --- | --- | --- | --- |
| BND-SYS | `src/runtime/boundary/system.{h,cpp}` | `try/catch` 包裹标准库/第三方可能抛异常构造（`std::thread`、`std::jthread`、`std::future::get` 等）；`std::system_error` 转换 | `std::expected<T, E>` 或 `bool` + 错误枚举 |
| BND-FFI | `src/runtime/boundary/ffi.h`（及与 C/QuickJS/OS ABI 直接交接的适配器文件） | `reinterpret_cast` 到 C 缓冲/字符视图；与 FFI 生命周期绑定的裸 `new`/`delete`；`JS_*Opaque` / finalizer | RAII 句柄/回调/`std::expected`；文件或函数标注 `BND-FFI` |

`script/check-cpp-boundaries.py` 会扫描 `src/` 下业务 C++ 代码，阻止 `try/catch/throw`、直接 `JS_*Opaque` 访问、裸 `new/delete` 与 `reinterpret_cast` 在边界/测试之外重新出现。新增边界目录必须在本文与守卫脚本 `ALLOW_PREFIXES` 同时登记并写明理由。

---

## 3. TUI（C++23 + RTXUI）

- TUI 位于 `src/demo/`，是 **C++23 + RTXUI** 的单进程参考/演示客户端（`thinking_tui`，链接 `thinking_runtime`；RTXUI v0.1.5 经 FetchContent 引入，MIT，HTML/CSS 模板 + `rtxui::Screen`；本仓不将 TUI 作为生产级交付物）。默认连接真实 `thinking::Host`（`TuiBackend` + OS 建议锁单实例；慢 invoke 在工作线程，事件经 `poll` 归约）；`--demo` 仅保留 mock UI 冒烟/快照；旧 `tui/` Bun+Ink 已删除（ADR 0024）。
- 业务/状态机在后端：`extensions/`（TS，运行在 QuickJS runtime 或测试垫片）与 C++ 内核/运行时；TUI 只做「渲染视图协议 + 发送 Host 命令」，不与内核共享状态；UI 线程经 `rtxui::PostDelayedTask` 轮询 `Host::poll` 并归约事件，慢 `invoke` 由后台工作线程 `Host::submit`，只有 UI 线程修改 RTXUI 组件状态。
- 输出暂按纯文本流式展示（`white-space: pre-wrap`，保留换行/缩进），**不要求 stream Markdown**；后续可作为增强使用 RTXUI `<markdown>` 或自绘。
- 交互参考 opencode TUI：顶部状态栏、可滚动转录（工具卡/thinking 折叠、审批卡、uncertain 卡、compaction）、队列面板、composer、右侧栏（会话信息/Todo/Tasks/子代理链接）、弹层（模型选择/会话列表/命令面板/帮助/检查面板/子代理只读/登录卡）、toast。
- RTXUI 组件代码遵守本文件 C++23 Minus 规约与 `thinking_enable_strict_warnings`（第三方 RTXUI 头经 SYSTEM 隔离）；`RTXUI_STRICT=1 RTXUI_HEADLESS=WxH` 冒烟、`tui_prototype`（mock `--demo` UI）与 `tui_host`（真实 Host/视图/SSE/登录即时事件）ctest 必绿；新增依赖须 MIT/BSD/Apache 免费商用许可。

## 4. Agent 执行清单

1. 代码能否在 `-std=c++23` + `thinking_enable_strict_warnings` 下零警告编译？
2. 可恢复错误是否用 `std::expected` / `std::optional` 处理，而非业务层 `try/catch`？
3. 是否避免协程、`deducing this`、Modules、多重实现继承、非 const 引用参数、自定义运算符、宏常量？
4. 例外是否收口在 §2.4 的隔离边界并在守卫脚本登记？
5. 是否通过 `cmake --build build -j 8`、`ctest --output-on-failure`（C++，含 `tui_prototype`/`tui_host`）与 `bun test`、`bun run typecheck`（TS 扩展）、`python3 script/check-cpp-boundaries.py`、`script/lint-cpp.sh`？
6. 新增命名是否遵守 `.clang-tidy` 的目标风格（类/结构 `CamelCase`、函数/变量 `camelBack`、成员 `m_`、常量 `kCamelCase`）？
