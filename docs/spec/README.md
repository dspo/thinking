# Thinking 规格与接续指南（给任意实施 agent）

> 本目录是 `docs/plan.md` 的细化规格：任何 coding agent 读完本目录即可继续实施，不需要额外上下文。
> 先读 `AGENTS.md` → `AGENTS.instructions.md`（C++ 规约）→ `.agents/skills/modern-cpp/SKILL.md`，再读本目录。

## 1. 当前状态（v0.1.0 发布）

本仓已完成 S1–S5 全部任务并通过验收（状态表 `docs/tasks/README.md`，发布摘要 `CHANGELOG.md`）：

| 路径 | 内容 |
|---|---|
| `src/kernel/` | durable log/checkpoint/blob/只读、fold、任务/调度/所有权、effect journal、signal、recipe 投影、视图分页/父链合并、fork |
| `src/runtime/` | Host 线程泵/命令/事件、QuickJS 池/确定性 step、`engine:*` 模块、fs/textfile/process/net/crypto/granted/llm-stream(三 wire)/mcp 执行器、codemode 沙箱、C ABI |
| `src/export/` + `include/thinking/` | Markdown/JSONL 导出、Host/session/export/C ABI 公开头 |
| `extensions/` | 13 个内建 bundle（generation/tool/coding/codemode/spill/subagent/approvals/compaction/reminders/instructions/skills/mcp/providers-opencode/misc）与构建管线 |
| `src/demo/` | C++23 + RTXUI 单进程 TUI 参考/演示客户端（非本仓生产级交付物；默认连接真实 `thinking_runtime` Host 命令/事件通道与视图协议；`--demo` 保留 mock 布局/键位/弹层快照） |
| `cli/` | `thinking_cli`（new/list/show/fold/view/prompt/watch/export/fork/rename/archive/host/version） |
| `tests/` | kernel/runtime/e2e/chaos/export/fork/view/consumption smoke + `tui_prototype`/`tui_host`（ctest 77）+ 扩展 Bun 单测（48） |
| `cmake/thinkingConfig.cmake.in` + `docs/consumption.md` | 安装态 `find_package(thinking CONFIG)` / FetchContent / C ABI 消费 |

完成态架构总览与索引见 `docs/architecture.md`；扩展指南见 `docs/extension-guide.md`；决策记录见 `docs/adr/README.md`。

## 2. 构建与测试命令

```sh
# C++（vcpkg 清单模式；使用本机 vcpkg 根）
cmake -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/Users/chenzhongrun/projects/dspo/Steer.app.vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build build -j 8
(cd build && ctest --output-on-failure)
python3 script/check-cpp-boundaries.py
script/lint-cpp.sh [文件...]          # clang-format + clang-tidy（需 build/compile_commands.json）

# TS 扩展 / TUI 测试
bun install
bun test
bun run typecheck                      # tsc --noEmit
```

依赖（均免费商用）：vcpkg 清单 `xxhash/curl/libuv/simdjson/sqlite3`；QuickJS-ng v0.18.0 与 RTXUI v0.1.5（FetchContent）；Bun/esbuild 仅扩展构建与 TS 测试。

## 3. 文档索引

| 文档 | 内容 |
|---|---|
| `docs/plan.md` | 公理、目标分层、五阶段（S1–S5）与退出条件、已定决策 D1–D14、吸收清单（v0.1 定稿） |
| `docs/architecture.md` | v0.1.0 完成态架构总览与文档索引 |
| `docs/consumption.md` / `docs/extension-guide.md` | 库消费指南 / 扩展作者指南 |
| `docs/adr/README.md` | 决策索引（D1–D14 + ADR 0001–0021） |
| `docs/spec/README.md`（本文） | 现状、命令、索引、通用约定（JSON/ID/命名/目录） |
| `docs/spec/log.md` | 日志文件格式、commit/op schema、校验、checkpoint/blob、只读打开、CRUD 规则 |
| `docs/spec/kernel.md` | SessionState/fold、entry/doc 词汇、Task 状态机/调度/所有权/等待/信号、Effect journal、Recipe、View 协议、fork/子会话 |
| `docs/spec/runtime.md` | 目标与公开 API（C++ 头 / C ABI）、Host 线程模型、QuickJS 池与确定性环境、engine:* 模块、效应 kind 表、providers（fs/process/net/llm-stream/mcp）、宿主 JSON 命令面、CLI |
| `docs/spec/extensions.md` | 扩展模型/打包、内建扩展规格（generation/tool/coding/codemode/subagent/approvals/compaction/spill/reminders/project_context/todo/mcp/opencode…）、系统提示词九段全文、压缩摘要提示词、重试分类表 |
| `docs/spec/tui.md` | C++23 + RTXUI TUI：真实 Host 接线、布局/键位（对齐 opencode）、弹层与命令、异步 invoke/取消、测试与已修复问题；`--demo` 快照见 `docs/tui-prototype.md` |
| `docs/spec/testing.md` | 七条不变量测法、混沌矩阵、fixture、各阶段验收清单 |
| `docs/tasks/README.md` + `docs/tasks/S1..S5.md` | **可委托任务卡**（48 个任务：目标/依赖/范围/要点/验收）、状态表、委托模板 |

## 4. 通用约定

### 4.1 JSON 与规范化哈希

- 全部持久化/协议 JSON 为 UTF-8；**数字必须是整数**（int64 范围内）；浮点禁止出现在内核持久化结构（扩展需要小数时自用整数微单位，如 `costMicros`）。
- `canonical(value)`：对象键按 **UTF-8 字节序**升序；无空白；字符串转义仅 `\"`、`\\`、控制字符 `<0x20`（小写 `\u00xx`），非 ASCII 原样 UTF-8；数组保持序；`-0` 写 `0`。
- 哈希函数统一 **XXH3_64bits**（libxxhash，已有依赖），输出 16 位小写 hex。适用：commit `crc`、`stateHash`、`bytesHash`；内容寻址（扩展 bundle、recipe 校验）同样用它（bundle 的 sha256 64hex 用于 registry hash，见 extensions.md）。
- 时间戳：`ts` 为 Unix epoch 毫秒（int64）。

### 4.2 命名与 ID

| 名称 | 格式 |
|---|---|
| sessionId | UUIDv7 小写带连字符（新建时生成） |
| entryId | `e-<seq>-<i>`（`i` 为该 commit 内 entry op 的 0 起序号） |
| taskId | `t-<seq>-<i>`（`i` 为该 commit 内 task create op 的 0 起序号） |
| recipeId | `r-<seq>-<i>` |
| effect key | `<taskId>:<phase>:<ordinal>`（ordinal 为该次 step 执行内第 n 次 effect 调用，0 起） |
| signal key | 字符串；约定：审批 `approval:<digest>`（digest = sha256(canonical({tool,args,paths?})) 前 32 hex），扩展自定用 `<ext>.<name>` |
| 扩展名/版本 | `^[a-z][a-z0-9-]*$`；语义化版本 `MAJOR.MINOR.PATCH`；引用写作 `name@version` |
| 文档名 | `^[a-z][a-z0-9_.-]*$`；扩展私有文档 `x.<ext>.<name>` |

### 4.3 目录规划（完成态）

```
include/thinking/{version.h, session.h, view.h, host.h, c_api.h}
src/kernel/{log/, state/, commit/, task/, effect/, signal/, recipe/, registry/, view/}
src/runtime/{boundary/, textfile/(已存在), js/, effect/, host/, clock/, loop/}
extensions/{builtin 与 providers 的 TS 源码；构建产物在 extensions/dist/}
src/demo/…                   # C++23 + RTXUI 单进程 TUI
cli/                         # thinking_cli（C++）
tests/{…}                    # C++/TS/Python/混沌
docs/{plan.md, spec/*.md}
```

### 4.4 定义完成（DoD）

每个子任务提交前必须：`cmake --build build -j 8` 零警告、`ctest` 绿（相关用例）、`bun test` 绿、`bun run typecheck` 零错、`python3 script/check-cpp-boundaries.py` 通过、`script/lint-cpp.sh` 通过；新增机制必须在对应 spec 文档与 `docs/spec/testing.md` 的验收表里有名字与用例。

## 5. 接续顺序（从零继续时）

1. 读 `docs/plan.md` §1–§4（公理/七不变量）与 §9（决策）；从 `docs/tasks/README.md` 取第一个未勾选任务（T1.1 起）。
2. 按 `docs/spec/log.md` 实现 S1（内核 log/fold/commit/snapshot/只读/迁移），用 `docs/spec/testing.md` S1 验收。
3. 按 `docs/spec/kernel.md` 实现 S2（task/signal/effect/recipe/view 数据结构），用假 StepExecutor 跑状态机测试。
4. 按 `docs/spec/runtime.md` 实现 S3（QuickJS 池、效应执行器、C ABI/poll、CLI、最小 TUI），按 `docs/spec/tui.md` 维护 `src/demo/`（C++23 + RTXUI）。
5. 按 `docs/spec/extensions.md` 实现 S4（扩展模型与内建扩展、系统提示词/提醒/压缩、opencode 接线）。
6. 按 `docs/plan.md` S5 收尾（导出、跨端、文档、v0.1 tag）。
