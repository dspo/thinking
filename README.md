# Thinking

**C++23 + QuickJS 的 durable agent kernel** —— 会话是一条提交日志，内核是日志上的确定性状态机与任务树，JS 与 OS 只是可弃的求值器与效应执行器，视图是日志的投影，扩展是唯一的能力入口。

当前状态：**v0.1.0 发布**（S1–S5 全部完成）。仓库自带 C++23/QuickJS 核心、内建扩展、CLI 与单进程 TUI，可在仓库内完整体验；外部宿主（如 Qink / Steer 的 Thinking sheet）可经 `find_package(thinking)` 或 C ABI 共享库嵌入。

> 计划与冻结规格：`docs/plan.md`、`docs/spec/`；完成态架构索引：`docs/architecture.md`；决策记录：`docs/adr/README.md`；发布记录：`CHANGELOG.md`。

## 特性

- **Durable kernel（零 QuickJS/libuv 依赖）**：追加式提交日志（crc/fsync/撕裂容忍/快照/只读游标/迁移）、确定性 fold、任务状态机与调度、所有权/abort、effect journal（pure/idempotent/atMostOnce + 一等 `effect_uncertain`）、typed signal、recipe 校验/投影、视图窗口/分页/gap/resume、fork 父链合并。
- **Runtime**：QuickJS 池（每 step 全新上下文、确定性时钟/随机/限额/超时/GC 断言）、`engine:*` 模块桥、fs/textfile hashline/process/net/crypto/granted/llm-stream（Anthropic + OpenAI Chat Completions + Responses）、ExecutionWorld 围栏、MCP stdio/HTTP 动态工具、Host 命令/事件通道、C ABI `libthinking_c`。
- **内建扩展**：`generation`（流式循环/工具批/重试/401/overflow/steering/follow_up）、`tool`/`approvals`（审批 gate）、`coding`（Read/Write/Edit hashline/Bash/Ls/Grep/Glob/read-image/todo）、`codemode`+`spill`（沙箱 journal/replay/spill）、`subagent`（fresh/history_seeded/background + abort 级联）、`compaction`（阈值/microcompact/熔断）、`reminders`、`instructions`、`skills`、`mcp`、`providers-opencode`、`misc`（title/usage/structured/warming）。
- **Surfaces**：`thinking_cli`（new/list/show/fold/view/prompt/watch/export/fork/rename/archive/host/version）；`tui/`（Bun+Ink 单进程通过 `bun:ffi` 加载 `libthinking_c`，Stream Markdown 全部件、登录卡/审批卡/检查面板/子代理只读页签/队列/命令补全/OSC52/OSC8）。
- **导出/消费**：确定性 Markdown/JSONL 导出；`cmake --install` 安装头/库/C ABI/扩展 bundles/CMake 配置；`find_package(thinking CONFIG)` 与 `FetchContent` 两种消费方式。

## 快速开始

依赖：macOS/Linux（Windows 分支已备，CI 见 `.github/workflows/ci.yml`）、CMake ≥ 3.24、Ninja、vcpkg（`vcpkg.json` 声明 xxhash/curl/libuv/simdjson/sqlite3；QuickJS-ng v0.18.0 经 FetchContent 获取）、Bun（构建内建扩展与 TUI 测试/运行）。

```sh
# 配置 + 构建（使用本机 vcpkg 根）
cmake -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake \
  -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j 8

# 全部门禁
(cd build && ctest --output-on-failure)      # 75 tests（含 e2e/chaos/export/fork/view/consumption_smoke）
bun install && bun test && bun run typecheck # 84 TUI/扩展/引擎测试 + strict tsc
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

### TUI（Bun + Ink，单进程）

```sh
bun install
bun tui/src/main.ts --sessions-root "$SESSIONS" --cwd "$PWD" --model <model> --provider <provider>
# 或指定共享库：THINKING_LIB=./build/libthinking_c.dylib bun tui/src/main.ts ...
```

TUI 直接经 `bun:ffi` 加载 C ABI 共享库 `libthinking_c`；支持会话列表、流式 Markdown、工具卡/审批卡/uncertain 卡、队列、登录卡（OpenCode device flow/API Key）、模型选择面板（目录/筛选/刷新）、检查面板（Tab 或 `/inspect`）、子代理只读页签、`/model /effort /compact /access /approval /fork /rename /export /login /new /sessions /inspect /help /quit`、`?` 帮助、OSC52/OSC8。

### 作为 C++ 库消费（find_package / FetchContent）

```cmake
find_package(thinking 0.1 CONFIG REQUIRED)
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

本项目的设计受 [pi-durable](https://github.com/earendil-works/pi)（`@earendil-works/pi-durable`，Earendil Works，MIT）公开文档所阐述的持久化 agent 运行时理念启发——提交日志、文档、持久任务、typed signal、扩展注册表、提交态视图。实现为原创（C++23 + QuickJS + TypeScript），不含其源码；详见 [`NOTICE`](NOTICE)。
