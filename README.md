# Thinking

**C++23 + QuickJS 的 durable agent kernel** —— 会话是一条提交日志，内核是日志上的确定性状态机与任务树，JS 与 OS 只是可弃的求值器与效应执行器，视图是日志的投影，扩展是唯一的能力入口。

当前状态：**v0.1.0 发布**（S1–S5 全部完成）。仓库自带 C++23/QuickJS 核心、内建扩展、CLI 与单进程参考 TUI，可在仓库内完整体验；外部宿主（如 Qink / Steer 的 Thinking sheet）按三块制品按需嵌入：`thinking-kernel`、`thinking-runtime`（QuickJS-ng 由宿主提供唯一一份）、`thinking-extensions`（预构建 JS 资源，无需 Bun）。

> 计划与冻结规格：`docs/plan.md`、`docs/spec/`；完成态架构索引：`docs/architecture.md`；决策记录：`docs/adr/README.md`；发布记录：`CHANGELOG.md`。

## 特性

- **Durable kernel（零 QuickJS/libuv 依赖）**：追加式提交日志（crc/fsync/撕裂容忍/checkpoint/blob/只读游标）、确定性 fold、任务状态机与调度、所有权/abort、effect journal（pure/idempotent/atMostOnce + 一等 `effect_uncertain`）、typed signal、recipe 校验/投影、视图窗口/分页/gap/resume、fork 父链合并。
- **Runtime**：QuickJS 池（每 step 全新上下文、确定性时钟/随机/限额/超时/GC 断言）、`engine:*` 模块桥、fs/textfile hashline/process/net/crypto/granted/llm-stream（Anthropic + OpenAI Chat Completions + Responses）、ExecutionWorld 围栏、MCP stdio/HTTP 动态工具、Host 命令/事件通道、C ABI `libthinking_c`。
- **内建扩展**：`generation`（流式循环/工具批/重试/401/overflow/steering/follow_up）、`tool`/`approvals`（审批 gate）、`coding`（Read/Write/Edit hashline/Bash/Ls/Grep/Glob/read-image/todo）、`codemode`+`spill`（沙箱 journal/replay/spill）、`subagent`（fresh/history_seeded/background + abort 级联）、`compaction`（阈值/microcompact/熔断）、`reminders`、`instructions`、`skills`、`mcp`、`providers-opencode`、`misc`（title/usage/structured/warming）。
- **Surfaces**：`thinking_cli`（new/list/show/fold/view/prompt/watch/export/fork/rename/archive/host/version）；`src/demo/`（C++23 + RTXUI 单进程参考/演示 TUI；本仓不将其作为生产级交付物；默认连接同进程 `thinking_runtime` Host 命令/事件通道与视图协议，含真实流式纯文本、工具/审批、队列、会话/模型/登录/导出/子代理只读；`--demo` 仅保留 UI 冒烟快照；见 `docs/spec/tui.md` / `docs/tui-prototype.md`）。
- **导出/消费**：确定性 Markdown/JSONL 导出；三块制品拆分：`thinking-kernel`（纯内核，仅 xxHash）、`thinking-runtime`（QuickJS 池/Host/效应/LLM/C ABI；QuickJS-ng 由宿主提供，prelude 编译期嵌入）、`thinking-extensions`（预构建 `manifest.json` + 每扩展一个 JS 文件）；`find_package(thinking-kernel / thinking-runtime CONFIG)` 与 `FetchContent` 两种消费方式；消费方无需 Bun。

## 快速开始

依赖：macOS/Linux（CI 见 `.github/workflows/ci.yml`；Windows 分支代码暂保留但当前不纳入 CI/验证）、CMake ≥ 3.24、Ninja、vcpkg（`vcpkg.json` 声明 xxhash/curl/libuv/simdjson/sqlite3；QuickJS-ng v0.18.0 顶层独立构建时经 FetchContent 自举，作为依赖时由宿主提供 `QuickJS::qjs`；RTXUI v0.1.5 仅构建 demo TUI 时 FetchContent）、Bun（仅维护者构建内建扩展/TS 测试；消费方不需要）。

```sh
# 配置 + 构建（使用本机 vcpkg 根）
cmake -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake \
  -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j 8

# 全部门禁
(cd build && ctest --output-on-failure)      # 77 tests（含 e2e/chaos/export/fork/view/consumption_smoke/tui_prototype/tui_host）
bun install && bun test && bun run typecheck # 48 扩展/引擎测试 + strict tsc
python3 script/check-cpp-boundaries.py
script/lint-cpp.sh <变更 C++ 文件...>
python3 script/check-docs-links.py

# sanitizer（阶段验收/CI 同款）
cmake -S . -B build-asan -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake \
  -DTHINKING_SANITIZERS=asan
cmake --build build-asan -j 8 && (cd build-asan && ctest --output-on-failure)

# 安装与消费冒烟（独立工程 find_package）
cmake --install build --prefix /opt/thinking
(cd build && ctest -R consumption_smoke --output-on-failure)

# 本地一键门禁脚本（可选 SAN=asan|ubsan|tsan）
CMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake ci/check.sh
```

## 用法

### CLI

```sh
SESSIONS=~/.local/share/thinking/sessions
./build/thinking_cli --sessions-root "$SESSIONS" new --cwd "$PWD" --title "Demo" --model <model> --provider <provider>
./build/thinking_cli --sessions-root "$SESSIONS" list
./build/thinking_cli --sessions-root "$SESSIONS" prompt <sessionId> "hello" [--mode prompt|steer|follow_up]
./build/thinking_cli --sessions-root "$SESSIONS" view <sessionId> [--json]
./build/thinking_cli --sessions-root "$SESSIONS" export <sessionId> --format markdown --out transcript.md
./build/thinking_cli --sessions-root "$SESSIONS" fork <sessionId> [--at-entry ENTRY_ID]
./build/thinking_cli --sessions-root "$SESSIONS" rename <sessionId> "New title"
./build/thinking_cli --sessions-root "$SESSIONS" archive <sessionId>
./build/thinking_cli --sessions-root "$SESSIONS" host   # JSON 行 stdin 命令 → stdout 响应/事件
```

### TUI 参考/演示客户端（`src/demo/`，C++23 + RTXUI；已接线真实 Host，非本仓生产级交付物）

```sh
./build/thinking_tui --sessions-root "$SESSIONS" --cwd "$PWD"   # 正式模式：恢复最近活跃会话；单实例锁 + 真实 Host
./build/thinking_tui --sessions-root "$SESSIONS" --cwd "$PWD" --new   # 强制新建会话（--session ID 可指定打开）
./build/thinking_tui --sessions-root "$SESSIONS" --cwd "$PWD" --model opencode-go/glm-5.2 --provider opencode-go
#   TUI 内：/new 新建（继承当前 cwd/model/provider）、/sessions 或 Ctrl+O 列表切换、/fork 分支、/rename 重命名
./build/thinking_tui --demo chat                                # --demo：mock 数据 UI 冒烟/截图（不读写真实会话）
./build/thinking_tui --demo approval                            # 另支持 model/sessions/login/login-code/inspect/help/subagent/streaming/queue/uncertain/palette 等
RTXUI_STRICT=1 RTXUI_HEADLESS=108x34 ./build/thinking_tui --demo chat < /dev/null   # 文字截图冒烟
```

2026-12-24 用户裁决（ADR 0024）：旧 `tui/`（Bun + Ink）已删除，改用 RTXUI 重写并已按批准原型完成真实接线：顶部状态栏、可滚动转录（user/assistant 仅样式区分、无文字标签、assistant 无左竖线；thinking/tool/uncertain 可折叠/审批/队列/流式纯文本）、右侧栏 Todo/Tasks/子代理只读、模型目录/会话列表/命令面板/检查面板/登录卡/帮助/toast；键位保持 Enter 发送、运行中 Enter follow_up、Ctrl+G steer、Ctrl+P/Ctrl+O/Ctrl+B/Ctrl+X leader、F1 帮助、鼠标交互。支持 `/model /effort /compact /access /approval /fork /rename /export /login /new /sessions /inspect /help /sidebar /quit`，登录事件由 `event:login` 驱动（慢 invoke 走工作线程，code 事件即时到达）；默认连接 `thinking::Host`，单实例锁用 OS 建议锁（flock/LockFileEx）。规格见 [`docs/spec/tui.md`](docs/spec/tui.md)，`--demo` 快照与接线摘要见 [`docs/tui-prototype.md`](docs/tui-prototype.md)。

### 作为 C++ 库消费（find_package / FetchContent）

三块制品：`thinking-kernel`（仅内核）、`thinking-runtime`（需宿主先提供 QuickJS-ng v0.18.0 的 `QuickJS::qjs` target）、`thinking-extensions`（预构建 JS 资源目录，运行时注入 `HostOptions.builtinsBundlePath`）。

```cmake
# 宿主根工程提供唯一一份 QuickJS::qjs（find_package(quickjs-ng) / FetchContent / 预编译包）
find_package(thinking-kernel CONFIG REQUIRED)
find_package(thinking-runtime CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE thinking::runtime)   # 或 thinking::kernel / thinking::c
```

```cpp
#include "thinking/host.h"

thinking::HostOptions options;
options.sessionsRoot = "/var/lib/my_app/sessions";
options.builtinsBundlePath = "/opt/thinking/share/thinking/extensions/manifest.json"; // 或 THINKING_BUILTINS_MANIFEST
options.clock = [] { return 1700000000000LL; };
auto host = thinking::Host::create(std::move(options));
thinking::CommandEnvelope cmd{1, "listSessions", thinking::kernel::Json::object()};
auto listed = (*host)->submit(cmd);
```

完整消费指南（安装树、注入项、C ABI、版本分层、FetchContent、依赖复用）：[`docs/consumption.md`](docs/consumption.md)。独立示例工程：[`tests/consumption_smoke/`](tests/consumption_smoke/)。

### 编写扩展

见 [`docs/extension-guide.md`](docs/extension-guide.md)：`defineExtension` 声明工具/任务/命令/sections/wraps/signals，`engine:*` 模块与 `StepCtx`，esbuild 打包为内容寻址 bundle，经 `HostOptions.extensionsDir/builtinsBundlePath` 或 `applyRegistry` 热加载。

## 文档索引

- 计划与冻结规格：[`docs/plan.md`](docs/plan.md)、[`docs/spec/README.md`](docs/spec/README.md)（log / kernel / runtime / extensions / tui / testing）
- 架构定稿：[`docs/architecture.md`](docs/architecture.md)
- 决策记录：[`docs/adr/README.md`](docs/adr/README.md)（D1–D14 + ADR 0001–0021）
- 库消费指南：[`docs/consumption.md`](docs/consumption.md)
- 扩展作者指南：[`docs/extension-guide.md`](docs/extension-guide.md)
- 任务状态：[`docs/tasks/README.md`](docs/tasks/README.md)；阶段 handoff：[`docs/handoff/`](docs/handoff/S5.md)
- 发布记录：[`CHANGELOG.md`](CHANGELOG.md)；第三方声明：[`NOTICE`](NOTICE)

## 许可

[MIT + NO CLAUDE License (MITNC-1.0)](LICENSE)（SPDX：`LicenseRef-MITNC-1.0`）。对所有人授予 MIT 式宽松许可，**除外 Anthropic, PBC 及其关联方**（不授予任何权利并保留全部 TDM 权利）；完整条款见 [`LICENSE`](LICENSE)。第三方依赖许可与声明见 [`NOTICE`](NOTICE)。

## 致意

TUI 采用 [RTXUI](https://github.com/ArthurSonzogni/RTXUI)（MIT，Arthur Sonzogni）构建；交互布局参考 opencode TUI 的公开界面设计。

本项目的设计受 [pi-durable](https://github.com/earendil-works/pi)（`@earendil-works/pi-durable`，Earendil Works，MIT）公开文档所阐述的持久化 agent 运行时理念启发——提交日志、文档、持久任务、typed signal、扩展注册表、提交态视图。实现为原创（C++23 + QuickJS + TypeScript），不含其源码；详见 [`NOTICE`](NOTICE)。
